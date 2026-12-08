#pragma once

#include <string>

namespace pr {

// The native number is scoped to its driver, not to the SQL dialect.
enum class DBErrorBackend { unknown, mysql };

struct DBErrorSnapshot {
    DBErrorBackend backend = DBErrorBackend::unknown;
    unsigned int native_code = 0;
    std::string sqlstate;
};

} // namespace pr
