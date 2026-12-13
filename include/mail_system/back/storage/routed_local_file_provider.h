#pragma once

#include "framework/storage/i_storage_provider.h"

namespace pr {
class LocalStorageRuntime;
}

namespace mail_system::storage {

// The root is the preprovisioned canonical directory checked by storage
// bootstrap. Only routed, immutable file-v1 mail bodies live here.
std::shared_ptr<pr::storage::IStorageProvider> make_routed_local_file_provider(
    std::string root, bool write_smtp, std::shared_ptr<pr::LocalStorageRuntime> runtime);

} // namespace mail_system::storage
