#pragma once
// Compatibility entry points for callers with an explicit local body path.
// Pure parsing and JSON codecs are available from mime_tree.h without file IO.
#include "mail_system/back/common/mime_metadata_store.h"
#include "mail_system/back/entities/mime_part.h"
#include "framework/storage/local_file_metadata_cache.h"
#include "framework/storage/local_file_read_stream.h"
#include "framework/storage/i_storage_provider.h"
#include "framework/thread_pool/thread_pool_base.h"

namespace mail_system {
inline CachedMimeMetadataStore local_mime_metadata_store() {
    static auto cache = std::make_shared<pr::storage::LocalFileMetadataCache>();
    return CachedMimeMetadataStore(cache);
}
inline CachedMimeMetadataStore mime_metadata_store_for(
    const std::shared_ptr<pr::storage::IStorageProvider>& provider) {
    // Only absence of a provider enables the legacy local-path adapter.
    if (!provider) return local_mime_metadata_store();
    return CachedMimeMetadataStore(std::dynamic_pointer_cast<pr::storage::IObjectMetadataCache>(provider));
}
inline bool save_mime_tree(const std::string& path, const MimePart& root) {
    auto store = local_mime_metadata_store();
    return save_mime_tree(store, path, root);
}
inline bool load_mime_tree(const std::string& path, MimePart& root) {
    auto store = local_mime_metadata_store();
    return load_mime_tree(store, path, root);
}
inline bool ensure_mime_tree(const std::string& path, std::string_view raw, MimePart& root) {
    auto store = local_mime_metadata_store();
    return ensure_mime_tree(store, path, raw, root);
}

// SMTP 预解析阈值（inbound_mime_parse_limit_bytes）之上、backfill_limit_bytes 之下
// 的大邮件：投递确认后交给 worker 池慢慢扫结构、回填 sidecar。
// 不触碰 session（区别于 parse_and_save_mime_tree 的 session 独占约束），
// 任何失败静默丢弃——IMAP 侧 ensure_mime_tree 的 miss 回填仍是兜底。
inline void schedule_mime_sidecar_backfill(
    const std::shared_ptr<pr::ThreadPoolBase>& worker,
    const std::shared_ptr<pr::storage::IStorageProvider>& provider,
    const std::string& body_key,
    std::uint64_t size,
    std::uint64_t backfill_limit_bytes)
{
    if (!worker || body_key.empty() || size == 0 || size > backfill_limit_bytes) return;
    auto store = mime_metadata_store_for(provider);
    MimePart probe;
    if (load_mime_tree(store, body_key, probe) &&
        probe.metadata_version >= kMimeMetadataVersion) return; // 已有缓存，不重扫
    worker->post([provider, body_key, store = std::move(store)]() mutable {
        try {
            pr::IoError err;
            std::string_view raw;
            std::unique_ptr<pr::IReadStream> stream;
            std::unique_ptr<pr::MappedReadStream> mapped;
            if (provider) {
                stream = provider->open_read(body_key, err);
            } else {
                mapped = pr::MappedReadStream::open(body_key, err);
                stream = std::move(mapped);
            }
            if (!stream || stream->empty()) return;
            raw = stream->view();
            MimePart root;
            parse_mime_tree(raw, root);
            if (root.type.empty()) return;
            save_mime_tree(store, body_key, root);
        } catch (...) { // backfill must never surface
        }
    });
}
}
