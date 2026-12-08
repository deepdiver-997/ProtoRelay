#include "mail_system/back/algorithm/snow.h"

#undef NDEBUG
#include <cassert>
#include <stdexcept>
#include <string_view>

namespace {

using namespace mail_system::algorithm;

void expect_identity(int64_t id, uint16_t worker, uint16_t datacenter) {
    assert(((id >> 12) & 31) == worker);
    assert(((id >> 17) & 31) == datacenter);
}

template <typename Exception, typename Fn>
void expect_rejected(Fn fn) {
    try {
        fn();
    } catch (const Exception&) {
        return;
    }
    assert(false && "Snowflake identity request should have been rejected");
}

void check_default_identity() {
    auto& generator = get_snowflake_generator();
    expect_identity(generator.next_id(), 0, 0);
    assert(&initialize_snowflake_generator(0, 0) == &generator);
    assert(&get_snowflake_generator(0) == &generator);
    expect_rejected<std::logic_error>([] { initialize_snowflake_generator(1, 0); });
    expect_rejected<std::logic_error>([] { get_snowflake_generator(0, 1); });
    expect_identity(get_snowflake_generator().next_id(), 0, 0);
}

void check_explicit_identity() {
    expect_rejected<std::invalid_argument>([] { initialize_snowflake_generator(32, 0); });
    expect_rejected<std::invalid_argument>([] { initialize_snowflake_generator(0, -1); });
    expect_rejected<std::invalid_argument>([] { get_snowflake_generator(65536, 0); });

    auto& generator = initialize_snowflake_generator(17, 31);
    const auto first = generator.next_id();
    expect_identity(first, 17, 31);
    assert(&initialize_snowflake_generator(17, 31) == &generator);
    assert(&get_snowflake_generator(17, 31) == &generator);
    assert(&get_snowflake_generator() == &generator);
    expect_rejected<std::logic_error>([] { initialize_snowflake_generator(18, 31); });
    expect_rejected<std::logic_error>([] { get_snowflake_generator(17, 30); });
    const auto second = get_snowflake_generator().next_id();
    expect_identity(second, 17, 31);
    assert(second > first);
    assert(generator.get_generated_count() == 2);
}

} // namespace

int main(int argc, char** argv) {
    // Each mode is run as its own process; the singleton is never reset.
    if (argc == 2 && std::string_view(argv[1]) == "--default") {
        check_default_identity();
    } else {
        assert(argc == 1);
        check_explicit_identity();
    }
}
