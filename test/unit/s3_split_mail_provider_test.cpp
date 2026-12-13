#undef NDEBUG
#include "mail_system/back/storage/routed_mail_body_provider.h"
#include "mail_system/back/storage/s3_split_mail_provider.h"
#include "mail_system/back/storage/s3_storage_provider.h"
#include "mail_system/back/storage/s3_upload_batcher.h"
#include "mail_system/back/storage/split_mail_format.h"

#include <curl/curl.h>

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace storage = mail_system::storage;
using pr::IoError;
using namespace std::chrono_literals;
using Event = std::pair<std::string, std::string>;
constexpr std::string_view kBucket = "/split-test";
constexpr std::string_view kFirstPart = "QUJD\r\nREVG";
constexpr std::string_view kSecondPart = "R0hJ\r\nSktM";
constexpr std::string_view kMail =
    "From: test@example.test\r\nContent-Type: multipart/mixed; boundary=Wire\r\n\r\n"
    "Preamble.\r\n"
    "--Wire\r\nContent-Type: text/plain\r\n\r\nKeep this body.\r\n"
    "--Wire\r\nContent-Type: application/octet-stream\r\n"
    "Content-Disposition: attachment; filename=a.bin\r\nContent-Transfer-Encoding: base64\r\n\r\n"
    "QUJD\r\nREVG\r\n"
    "--Wire\r\nContent-Type: application/octet-stream\r\n"
    "Content-Disposition: attachment; filename=b.bin\r\nContent-Transfer-Encoding: base64\r\n\r\n"
    "R0hJ\r\nSktM\r\n"
    "--Wire--\r\nEpilogue.";

// Minimal HTTP fixture for requests sent by the actual curl-backed S3 driver.
// No AWS service, DNS, redirects, or externally reachable listeners are involved.
class LoopbackS3 {
public:
    LoopbackS3() {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(listener_ >= 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(::bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
        assert(::listen(listener_, 8) == 0);
        socklen_t length = sizeof(address);
        assert(::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this] { serve(); });
    }

    ~LoopbackS3() {
        stopping_ = true;
        worker_.join();
        ::close(listener_);
    }

    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }

    bool has(const std::string& key) {
        const std::lock_guard<std::mutex> lock(mutex_);
        return objects_.count(key) != 0;
    }

    std::string object(const std::string& key) {
        const std::lock_guard<std::mutex> lock(mutex_);
        return objects_.at(key);
    }

    void reject_put(const std::string& key) {
        const std::lock_guard<std::mutex> lock(mutex_);
        reject_put_ = key;
    }

    void drop_put_reply(const std::string& key, unsigned times) {
        const std::lock_guard<std::mutex> lock(mutex_);
        drop_put_key_ = key;
        drop_put_count_ = times;
    }

    std::vector<Event> take_events() {
        const std::lock_guard<std::mutex> lock(mutex_);
        return std::exchange(events_, {});
    }

private:
    static void send_all(int fd, std::string_view data) {
        while (!data.empty()) {
#if defined(MSG_NOSIGNAL)
            const auto n = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
#else
            const auto n = ::send(fd, data.data(), data.size(), 0);
#endif
            if (n < 0 && errno == EINTR) continue;
            assert(n > 0);
            data.remove_prefix(static_cast<std::size_t>(n));
        }
    }

    static void receive_more(int fd, std::string& data) {
        char buffer[4096];
        ssize_t n;
        do { n = ::recv(fd, buffer, sizeof(buffer), 0); } while (n < 0 && errno == EINTR);
        assert(n > 0);
        data.append(buffer, static_cast<std::size_t>(n));
    }

    void serve() {
        while (!stopping_) {
            pollfd ready{listener_, POLLIN, 0};
            const int result = ::poll(&ready, 1, 50);
            if (result < 0 && errno == EINTR) continue;
            assert(result >= 0);
            if (result == 0) continue;
            assert(ready.revents & POLLIN);
            const int fd = ::accept(listener_, nullptr, nullptr);
            if (fd < 0 && errno == EINTR) continue;
            assert(fd >= 0);
            const timeval timeout{3, 0};
            assert(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
            assert(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0);
#if defined(SO_NOSIGPIPE)
            const int no_sigpipe = 1;
            assert(::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) == 0);
#endif
            handle_request(fd);
            ::close(fd);
        }
    }

    void handle_request(int fd) {
        std::string wire;
        auto header_end = wire.find("\r\n\r\n");
        while (header_end == std::string::npos) {
            assert(wire.size() < 16 * 1024);
            receive_more(fd, wire);
            header_end = wire.find("\r\n\r\n");
        }
        const auto request_line_end = wire.find("\r\n");
        const auto first_space = wire.find(' ');
        const auto second_space = wire.find(' ', first_space + 1);
        assert(first_space < second_space && second_space < request_line_end);
        const auto method = wire.substr(0, first_space);
        const auto target = wire.substr(first_space + 1, second_space - first_space - 1);
        assert(target == kBucket ||
               (target.size() > kBucket.size() && target.compare(0, kBucket.size(), kBucket) == 0 &&
                target[kBucket.size()] == '/'));
        const auto key = target == kBucket ? std::string() : target.substr(kBucket.size() + 1);

        std::size_t content_length = 0;
        bool expect_continue = false;
        for (auto pos = request_line_end + 2; pos < header_end;) {
            const auto end = wire.find("\r\n", pos);
            const auto colon = wire.find(':', pos);
            assert(colon < end);
            auto name = wire.substr(pos, colon - pos);
            for (auto& c : name) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (name == "content-length") {
                const auto value = wire.find_first_not_of(" \t", colon + 1);
                assert(value < end);
                const auto parsed = std::from_chars(wire.data() + value, wire.data() + end, content_length);
                assert(parsed.ec == std::errc{} && parsed.ptr == wire.data() + end);
            } else if (name == "expect") {
                expect_continue = wire.find("100-continue", colon + 1) < end;
            }
            pos = end + 2;
        }
        assert(content_length < 1024 * 1024);
        if (expect_continue) send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n");
        const auto body_start = header_end + 4;
        while (wire.size() < body_start + content_length) receive_more(fd, wire);

        std::string_view status = "200 OK";
        std::string response;
        std::size_t response_length = 0;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            events_.emplace_back(method, key);
            if (method == "PUT") {
                if (key == reject_put_) status = "403 Forbidden";
                else {
                    objects_[key] = wire.substr(body_start, content_length);
                    if (key == drop_put_key_ && drop_put_count_ != 0) {
                        --drop_put_count_;
                        return;
                    }
                }
            } else if (method == "DELETE") {
                objects_.erase(key);
                status = "204 No Content";
            } else if (method == "GET" || method == "HEAD") {
                if (method != "HEAD" || !key.empty()) {
                    const auto found = objects_.find(key);
                    if (found == objects_.end()) status = "404 Not Found";
                    else {
                        response_length = found->second.size();
                        if (method == "GET") response = found->second;
                    }
                }
            } else {
                assert(false && "unexpected method");
            }
        }
        std::string headers = "HTTP/1.1 ";
        headers.append(status);
        headers += "\r\nConnection: close\r\nContent-Length: " + std::to_string(response_length) + "\r\n\r\n";
        send_all(fd, headers);
        send_all(fd, response);
    }

    int listener_ = -1;
    unsigned short port_ = 0;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
    std::mutex mutex_;
    std::map<std::string, std::string> objects_;
    std::vector<Event> events_;
    std::string reject_put_;
    std::string drop_put_key_;
    unsigned drop_put_count_ = 0;
};

std::shared_ptr<storage::S3StorageProvider> s3_client(const LoopbackS3& server) {
    return std::make_shared<storage::S3StorageProvider>(server.endpoint(), "split-test", "test-key", "test-secret",
                                                       "us-east-1", 2000);
}

std::unique_ptr<pr::IWriteStream> buffered_write(storage::S3SplitMailProvider& provider,
                                                 const std::string& key, std::string_view bytes) {
    IoError error;
    auto stream = provider.open_write(key, error);
    assert(stream);
    const auto middle = bytes.size() / 2;
    assert(stream->write_at(0, bytes.data(), middle, error));
    assert(stream->write_at(middle, bytes.data() + middle, bytes.size() - middle, error));
    return stream;
}

template<class T>
T bounded_get(std::future<T>& future) {
    assert(future.wait_for(8s) == std::future_status::ready);
    return future.get();
}

std::pair<bool, IoError> commit(pr::IWriteStream& stream) {
    auto result = std::make_shared<std::promise<std::pair<bool, IoError>>>();
    auto future = result->get_future();
    stream.commit_async([result](bool ok, const IoError& error) { result->set_value({ok, error}); });
    return bounded_get(future);
}

void exercise_real_s3_http() {
    LoopbackS3 server;
    auto client = s3_client(server);
    storage::S3UploadBatcher::Limits limits;
    limits.batch_wait = 0ms;
    limits.max_active_uploads = 1; // deterministic observation of part-0 before injected part-1 failure
    auto uploads = std::make_shared<storage::S3UploadBatcher>(limits);
    storage::S3SplitMailProvider writer(client,
        [client](const std::string& key, std::string_view bytes, IoError& error) {
            return client->put_object(key, bytes.data(), bytes.size(), error);
        }, uploads, 1024 * 1024);

    IoError error;
    assert(writer.ensure_ready(error));
    const auto key = writer.build_smtp_mail_body_key(42);
    const auto p0 = key + "/part-0";
    const auto p1 = key + "/part-1";
    assert(storage::is_split_mail_key(key) && writer.build_mail_body_key(42) == "mail/42");
    assert(!server.has(key));
    auto stream = buffered_write(writer, key, kMail);
    assert(!server.has(key) && !server.has(p0));
    server.take_events();
    assert(commit(*stream).first);
    assert((server.take_events() == std::vector<Event>{{"PUT", p0}, {"PUT", p1}, {"PUT", key}}));
    assert(server.object(p0) == kFirstPart && server.object(p1) == kSecondPart);
    const auto root = server.object(key);
    storage::SplitMailLayout layout{};
    std::string_view skeleton;
    assert(storage::decode_split_mail_root(root, layout, skeleton) && layout.parts.size() == 2);
    assert(skeleton.find(kFirstPart) == skeleton.npos && skeleton.find(kSecondPart) == skeleton.npos);

    // A new instance has no batcher or PUT callback and only knows the stored key.
    storage::S3SplitMailProvider reader(s3_client(server), {}, nullptr, 0);
    assert(reader.build_smtp_mail_body_key(42) == "mail/42");
    assert(!reader.open_write(key, error) && !error.retryable());
    std::uint64_t size = 0;
    assert(reader.object_size(key, size, error) && size == kMail.size());
    assert((server.take_events() == std::vector<Event>{{"GET", key}}));
    std::string restored;
    assert(reader.read_all(key, restored, error) && restored == kMail);
    assert((server.take_events() == std::vector<Event>{{"GET", key}, {"GET", p0}, {"GET", p1}}));
    std::promise<std::string> opened;
    auto opened_future = opened.get_future();
    reader.async_open_read(key, [&opened](std::unique_ptr<pr::IReadStream> input, const IoError&) {
        assert(input);
        opened.set_value(std::string(input->view()));
    });
    assert(bounded_get(opened_future) == kMail);
    std::promise<std::uint64_t> sized;
    auto sized_future = sized.get_future();
    reader.async_object_size(key, [&sized](bool ok, std::uint64_t reported, const IoError&) {
        assert(ok);
        sized.set_value(reported);
    });
    assert(bounded_get(sized_future) == kMail.size());

    const auto legacy_key = reader.build_mail_body_key(42);
    constexpr char legacy_wire[] = "Subject: legacy\r\n\r\nraw\0mail";
    const std::string legacy(legacy_wire, sizeof(legacy_wire) - 1);
    auto legacy_stream = buffered_write(writer, legacy_key, legacy);
    assert(commit(*legacy_stream).first);
    assert(server.object(legacy_key) == legacy);
    assert(reader.read_all(legacy_key, restored, error) && restored == legacy);

    const auto raw_key = writer.build_smtp_mail_body_key(42);
    assert(raw_key != key);
    auto raw_stream = buffered_write(writer, raw_key, legacy);
    server.take_events();
    assert(commit(*raw_stream).first);
    assert((server.take_events() == std::vector<Event>{{"PUT", raw_key}}));
    const auto raw_root = server.object(raw_key);
    assert(storage::decode_split_mail_root(raw_root, layout, skeleton) && layout.parts.empty());
    assert(reader.read_all(raw_key, restored, error) && restored == legacy);
    assert(reader.read_all(key, restored, error) && restored == kMail);

    auto archived = std::make_shared<storage::S3SplitMailProvider>(s3_client(server),
                                                                  storage::S3SplitMailProvider::Put{}, nullptr, 0);
    auto sources = std::make_shared<const storage::MailBodySources>(storage::MailBodySources{
        {"archive", {storage::MailBodySourceKind::s3_split, archived}},
    });
    storage::RoutedMailBodyProvider routed(client, sources, {});
    const auto routed_key = storage::make_routed_mail_body_locator("archive", key);
    assert(!routed_key.empty() && routed.read_all(routed_key, restored, error) && restored == kMail);
    assert(routed.read_all(storage::make_routed_mail_body_locator("archive", raw_key), restored, error) && restored == legacy);
    assert(!routed.open_download(routed_key, error)); // Not the physical manifest.
    assert(!routed.read_all(storage::make_routed_mail_body_locator("elsewhere", key), restored, error));

    // Same-size corruption forces digest verification rather than only a length check.
    const std::string corrupt_part(kSecondPart.size(), 'X');
    assert(client->put_object(p1, corrupt_part.data(), corrupt_part.size(), error));
    assert(!reader.read_all(key, restored, error) && restored.empty() && error.retryable());
    assert(client->remove_object(p1, error));
    assert(!reader.read_all(key, restored, error) && restored.empty() && error.retryable());
    assert(client->put_object(p1, kSecondPart.data(), kSecondPart.size(), error));
    assert(reader.read_all(key, restored, error) && restored == kMail);

    const auto failed = writer.build_smtp_mail_body_key(42);
    const auto failed_first = failed + "/part-0";
    const auto failed_second = failed + "/part-1";
    server.reject_put(failed_second);
    auto failed_stream = buffered_write(writer, failed, kMail);
    server.take_events();
    const auto outcome = commit(*failed_stream);
    assert(!outcome.first && !outcome.second.retryable() && outcome.second.code == 403);
    assert((server.take_events() == std::vector<Event>{
        {"PUT", failed_first}, {"PUT", failed_second}, {"DELETE", failed_first}}));
    assert(!server.has(failed) && !server.has(failed_first) && !server.has(failed_second));
    assert(reader.read_all(key, restored, error) && restored == kMail);

    const auto ambiguous = writer.build_smtp_mail_body_key(42);
    server.drop_put_reply(ambiguous, 2);
    auto ambiguous_stream = buffered_write(writer, ambiguous, kMail);
    server.take_events();
    const auto ambiguous_outcome = commit(*ambiguous_stream);
    assert(!ambiguous_outcome.first && ambiguous_outcome.second.retryable());
    assert((server.take_events() == std::vector<Event>{{"PUT", ambiguous + "/part-0"},
        {"PUT", ambiguous + "/part-1"}, {"PUT", ambiguous}, {"PUT", ambiguous}}));
    // The fake persisted both unacknowledged requests. Keep the attempt together for reconciliation.
    assert(reader.read_all(ambiguous, restored, error) && restored == kMail);

    assert(reader.remove_object(key, error));
    assert(!server.has(key) && !server.has(p0) && !server.has(p1));
    assert(server.has(raw_key) && server.has(legacy_key));
    uploads->close();
}

} // namespace

int main() {
    // The surrounding test runner may have proxy variables set; bypass them for the
    // sole destination, the test's numeric loopback address.
    assert(::setenv("NO_PROXY", "127.0.0.1", 1) == 0);
    assert(::setenv("no_proxy", "127.0.0.1", 1) == 0);
    assert(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    exercise_real_s3_http();
    curl_global_cleanup();
    std::cout << "S3 split-mail loopback transport contracts passed\n";
}
