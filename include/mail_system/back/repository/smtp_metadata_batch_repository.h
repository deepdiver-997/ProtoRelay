#pragma once

#include "mail_system/back/repository/persistence_repository.h"

namespace mail_system::repository {

// Experimental single-lane metadata writer. Sizes 1, 4 and 8 use the same
// transaction path. Startup must restrict use to a local, isolated test DB.
// Completions can run on the writer (or inline on admission failure); they must
// not wait for work submitted to this repository.
std::shared_ptr<IPersistenceRepository> make_smtp_metadata_batch_repository(
    std::shared_ptr<router::IShardRouter>, std::size_t max_records, bool multi_row = false);

} // namespace mail_system::repository
