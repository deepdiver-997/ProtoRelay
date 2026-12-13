#undef NDEBUG
#include "mail_system/back/storage/mail_body_writer.h"
#include "mail_system/back/storage/routed_mail_body_provider.h"

#include <cassert>

using namespace mail_system::storage;

namespace {
constexpr char nonce[] = "0123456789abcdef0123456789abcdef";
const std::string file_key = std::string("file-v1/42/") + nonce;
const std::string split_key = std::string("mail-split-v1/42-") + nonce;
const std::string final_segment = std::string("local-segment-v1/") + nonce + "/128/42/42";
const std::string pending_segment = std::string("local-segment-v1/pending/42/") + nonce;

class Store final : public pr::storage::IStorageProvider,
                    public IMailObjectKeyLayout,
                    public pr::storage::IObjectMetadataCache {
public:
    bool ensure_ready(pr::IoError&) override { return true; }
    std::string build_mail_body_key(std::uint64_t id) override { return "mail/" + std::to_string(id); }
    std::string build_smtp_mail_body_key(std::uint64_t id) override {
        return "file-v1/" + std::to_string(id) + '/' + nonce;
    }
    std::string build_attachment_key(std::uint64_t, const std::string& name) override { return "attachment/" + name; }
    bool append_binary(const std::string& key, const char* data, std::size_t size, pr::IoError&) override {
        objects[key].append(data, size);
        ++writes;
        return true;
    }
    bool remove_object(const std::string& key, pr::IoError&) override { return objects.erase(key) != 0; }
    bool read_all(const std::string& key, std::string& out, pr::IoError& error) override {
        const auto pos = objects.find(key);
        if (pos == objects.end()) {
            error = pr::IoError::permanent("not found");
            return false;
        }
        out = pos->second;
        return true;
    }
    void async_read_all(const std::string& key, ReadAllCallback cb) override {
        read = [this, key, cb = std::move(cb)] {
            pr::IoError error;
            std::string data;
            const bool ok = read_all(key, data, error);
            cb(ok, std::move(data), error);
        };
    }
    bool load_metadata(const std::string&, const std::string&, std::string& out) override {
        out = "legacy-cache";
        return true;
    }
    bool save_metadata(const std::string&, const std::string&, const std::string&) override { return true; }

    std::unordered_map<std::string, std::string> objects;
    std::function<void()> read;
    unsigned writes = 0;
};

void validates_final_body_key() {
    const auto part = make_routed_mail_body_locator("east_1", split_key);
    assert(valid_routed_mail_body_locator(part, 42));
    assert(!valid_routed_mail_body_locator(part, 41));
    assert(make_routed_mail_body_locator("east_1", final_segment) == "mail-store-v1/east_1/" + final_segment);
    assert(make_routed_mail_body_locator("east_1", pending_segment).empty());
    assert(make_routed_mail_body_locator("east_1", split_key + "/part-0").empty());
    assert(make_routed_mail_body_locator("east_1", "../42").empty());
    assert(make_routed_mail_body_locator("east_1", "file-v1/042/" + std::string(nonce)).empty());
    assert(make_routed_mail_body_locator("east_1", std::string(256, 'a')).empty());
    assert(make_routed_mail_body_locator("../east", split_key).empty());
    assert(make_routed_mail_body_locator(std::string(33, 'x'), file_key).empty());
    assert(!valid_routed_mail_body_locator("mail-store-v2/east_1/" + split_key, 42));
    assert(is_versioned_mail_body_key("mail-store-v2/east_1/" + split_key));
}

void routes_reads_and_pins_writes() {
    auto legacy = std::make_shared<Store>();
    auto a = std::make_shared<Store>();
    auto b = std::make_shared<Store>();
    auto s3 = std::make_shared<Store>();
    auto sources = std::make_shared<const MailBodySources>(MailBodySources{
        {"a", {MailBodySourceKind::local_file, a}}, {"b", {MailBodySourceKind::local_file, b}},
        {"remote", {MailBodySourceKind::s3_split, s3}},
    });
    const auto path_a = make_routed_mail_body_locator("a", file_key);
    const auto path_b = make_routed_mail_body_locator("b", file_key);
    const auto path_c = make_routed_mail_body_locator("unknown", file_key);
    const auto path_s3 = make_routed_mail_body_locator("remote", split_key);
    const auto wrong_layout = make_routed_mail_body_locator("remote", file_key);
    a->objects[file_key] = "a-body";
    s3->objects[split_key] = "remote-body";
    legacy->objects[path_a] = "collision";
    legacy->objects[path_c] = "collision";
    legacy->objects["mail/42"] = "old-body";
    auto writer = std::make_shared<RoutedMailBodyProvider>(legacy, sources, "b");
    assert(writer->build_mail_body_key(42) == "mail/42");
    auto body = MailBodyWriter::open_smtp(writer, 42, {});
    pr::IoError error;
    assert(body->write("b-body", 6, error));
    unsigned complete = 0;
    body->commit_body_async([&](std::optional<CommittedMailBody> committed, const pr::IoError&) {
        assert(committed && committed->locator == path_b && committed->requires_provider);
        assert(committed->requires_confirmed_publication);
        ++complete;
    });
    assert(complete == 1 && b->writes == 1 && a->writes == 0 && legacy->writes == 0);

    RoutedMailBodyProvider reader(legacy, sources, {});
    assert(!reader.has_active_smtp_writer());
    std::string out;
    assert(reader.read_all(path_a, out, error) && out == "a-body");
    assert(reader.read_all(path_b, out, error) && out == "b-body");
    const auto stream = reader.open_read(path_s3, error);
    assert(stream && stream->view() == "remote-body");
    assert(!reader.open_download(path_s3, error));
    std::uint64_t size = 0;
    assert(reader.object_size(path_s3, size, error) && size == 11);
    assert(reader.read_all("mail/42", out, error) && out == "old-body");
    assert(!reader.read_all(path_c, out, error) && out.empty());
    assert(!reader.read_all(wrong_layout, out, error));
    assert(!can_use_mail_body_provider(legacy.get(), path_a, 42));
    assert(!can_use_mail_body_provider(&reader, path_a, 41));
    assert(!reader.load_metadata(path_a, "mime", out));
    assert(reader.load_metadata("mail/42", "mime", out) && out == "legacy-cache");
    assert(!reader.remove_object(path_a, error));
    assert(!writer->remove_object(path_a, error));

    bool read = false;
    reader.async_read_all(path_b, [&](bool ok, std::string value, const pr::IoError&) {
        assert(ok && value == "b-body");
        read = true;
    });
    assert(!read && b->read && !a->read);
    b->read();
    assert(read);
    assert(writer->remove_object(path_b, error));
    assert(!reader.read_all(path_b, out, error));
    assert(reader.read_all(path_a, out, error) && out == "a-body");
}
} // namespace

int main() {
    validates_final_body_key();
    routes_reads_and_pins_writes();
}
