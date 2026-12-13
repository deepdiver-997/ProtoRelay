#ifdef NDEBUG
#undef NDEBUG
#endif

#include "mail_system/back/storage/routed_local_file_provider.h"

#include "framework/storage/local_storage_runtime.h"
#include "mail_system/back/storage/mail_object_key_layout.h"
#include "mail_system/back/storage/routed_mail_body_locator.h"

#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using mail_system::storage::IMailObjectKeyLayout;
using mail_system::storage::make_routed_local_file_provider;
using mail_system::storage::parse_routed_file_key;
using pr::IoError;

struct Directory {
    Directory() {
        auto pattern = (fs::temp_directory_path() / "protorelay_routed_local_XXXXXX").string();
        assert(::mkdtemp(pattern.data()));
        path = fs::canonical(pattern);
        root = path / "routed";
        fs::create_directory(root);
    }
    ~Directory() { std::error_code ec; fs::remove_all(path, ec); }
    fs::path path, root;
};

void round_trip_and_exclusive_cleanup() {
    Directory dir;
    auto runtime = std::make_shared<pr::LocalStorageRuntime>();
    auto writer = make_routed_local_file_provider(dir.root.string(), true, runtime);
    auto reader = make_routed_local_file_provider(dir.root.string(), false, nullptr);
    auto& layout = dynamic_cast<IMailObjectKeyLayout&>(*writer);
    auto& read_layout = dynamic_cast<IMailObjectKeyLayout&>(*reader);
    IoError error;
    assert(writer->ensure_ready(error) && reader->ensure_ready(error));
    assert(read_layout.build_smtp_mail_body_key(42).empty());
    assert(layout.build_attachment_key(42, "name").empty());
    assert(layout.build_smtp_mail_body_key(0).empty());
    const auto key = layout.build_smtp_mail_body_key(42);
    const auto second_key = layout.build_smtp_mail_body_key(42);
    assert(key != second_key);
    std::uint64_t id = 0;
    assert(parse_routed_file_key(key, id) && id == 42);
    const auto path = dir.root / ("42-" + key.substr(key.size() - 32));

    const std::string message("abc\0def", 7);
    auto stream = writer->open_write(key, error);
    assert(stream && stream->write_at(0, message.data(), 3, error));
    assert(!writer->open_write(key, error) && error.code == EEXIST);
    assert(!reader->open_write(second_key, error) && error.code == EROFS);
    assert(!writer->append_binary(key, "x", 1, error) && error.code == ENOTSUP);
    assert(stream->write_at(3, message.data() + 3, message.size() - 3, error));
    assert(runtime->snapshot().uncommitted_bytes == message.size());
    assert(stream->commit(error));
    stream.reset();
    assert(runtime->snapshot().uncommitted_bytes == 0);
    assert(fs::file_size(path) == message.size());
    assert(!writer->open_write(key, error) && error.code == EEXIST);
    assert(!reader->remove_object(key, error) && error.code == EROFS);

    std::uint64_t size = 0;
    assert(reader->object_size(key, size, error) && size == message.size());
    std::string bytes;
    assert(reader->read_all(key, bytes, error) && bytes == message);
    auto read = reader->open_read(key, error);
    assert(read && read->view() == message);
    auto download = reader->open_download(key, error);
    assert(download && download->size() == message.size());
    char chunk[4];
    std::size_t count = 0;
    assert(download->read_at(2, chunk, sizeof(chunk), count, error) && count == sizeof(chunk));
    assert(std::string_view(chunk, count) == std::string_view(message).substr(2, count));
    assert(download->read_at(size, chunk, sizeof(chunk), count, error) && count == 0);
    assert(!download->read_at(size + 1, chunk, sizeof(chunk), count, error));

    auto second = writer->open_write(second_key, error);
    assert(second && second->write_at(0, "x", 1, error));
    second->abort();
    assert(!reader->object_size(second_key, size, error));
    assert(reader->read_all(key, bytes, error) && bytes == message);
    assert(writer->remove_object(key, error) && !fs::exists(path));
    assert(writer->remove_object(key, error));
    assert(!reader->read_all(key, bytes, error) && bytes.empty());
}

void rejects_unconfined_or_unsupported_keys() {
    Directory dir;
    IoError error;
    auto writer = make_routed_local_file_provider(dir.root.string(), true, nullptr);
    assert(writer->ensure_ready(error));
    const auto absent_root = dir.path / "absent";
    auto absent = make_routed_local_file_provider(absent_root.string(), true, nullptr);
    assert(!absent->ensure_ready(error) && !fs::exists(absent_root));

    const auto outside = dir.path / "outside";
    std::ofstream(outside) << "outside";
    std::ofstream(dir.root / "7") << "legacy";
    const std::string nonce(32, 'a');
    const std::string key = "file-v1/7/" + nonce;
    const auto path = dir.root / ("7-" + nonce);
    std::string bytes;
    std::uint64_t size = 0;
    assert(!writer->read_all(key, bytes, error)); // No numeric/legacy fallback.
    fs::create_symlink(outside, path);
    for (const auto& bad : {outside.string(), std::string("../outside"), "7-" + nonce,
                            "file-v1/../" + nonce, "file-v1/07/" + nonce, "file-v1/7/" + std::string(32, 'A'),
                            key + "/extra", key + ".mime", key + std::string("\0extra", 6), key}) {
        assert(!writer->read_all(bad, bytes, error));
        assert(!writer->object_size(bad, size, error));
        assert(!writer->open_read(bad, error));
        assert(!writer->open_download(bad, error));
        assert(!writer->open_write(bad, error));
        assert(!writer->remove_object(bad, error));
    }
    assert(fs::is_symlink(path) && fs::file_size(outside) == 7);
    fs::remove(path);
    fs::create_directory(path);
    assert(!writer->open_download(key, error));
    assert(!writer->open_write(key, error));
    assert(!writer->remove_object(key, error));
}
} // namespace

int main() {
    round_trip_and_exclusive_cleanup();
    rejects_unconfined_or_unsupported_keys();
    std::cout << "routed_local_file_provider_test: 2 cases passed\n";
}
