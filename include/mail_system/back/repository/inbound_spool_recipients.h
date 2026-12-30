#pragma once

#include "mail_system/back/repository/persistence_repository.h"
#include "mail_system/back/db/db_pool.h"

namespace mail_system::repository {

inline constexpr std::size_t inbound_spool_max_recipients = 100;

enum class InboundSpoolLookup { found, unknown, too_many, unavailable };

struct InboundSpoolRecipients {
    InboundSpoolLookup status = InboundSpoolLookup::unavailable;
    std::vector<InboundSpoolTarget> targets;
};

// Run on a worker against the same MySQL writer used for publication. Keep a
// failed lookup distinct from a confirmed missing address.
InboundSpoolRecipients resolve_inbound_spool_recipients(DBPool& db, const std::string& address,
                                                       const std::vector<std::string>& local_domains);

} // namespace mail_system::repository
