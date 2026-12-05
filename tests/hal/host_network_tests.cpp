#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>

#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_network.h"

TEST_CASE("host resolver cancellation is bounded and normal results match blocking resolution") {
    auto host = ogplay::hal::CreateSystemHostNetwork();
    const auto begin = ogplay::hal::Clock::SteadyTimestampNs();
    const auto cancelled = host->ResolveCancellable("localhost", [] { return true; });
    CHECK(ogplay::hal::Clock::SteadyTimestampNs() - begin < 500'000'000);
    CHECK_FALSE(cancelled.found);
    CHECK(cancelled.addresses.empty());
    CHECK(cancelled.canonical_name.empty());

    unsigned checks{};
    const auto pending_begin = ogplay::hal::Clock::SteadyTimestampNs();
    const auto pending = host->ResolveCancellable("localhost", [&] { return ++checks > 1; });
    CHECK(ogplay::hal::Clock::SteadyTimestampNs() - pending_begin < 500'000'000);
    CHECK_FALSE(pending.found);
    CHECK(pending.addresses.empty());

    const auto expected = host->Resolve("localhost");
    REQUIRE(expected.found);
    const auto result = host->ResolveCancellable("localhost", [] { return false; });
    CHECK(result.found == expected.found);
    CHECK(result.canonical_name == expected.canonical_name);
    CHECK(result.addresses.size() == expected.addresses.size());
    for (const auto& address : expected.addresses)
        CHECK(std::find(result.addresses.begin(), result.addresses.end(), address) != result.addresses.end());
}
