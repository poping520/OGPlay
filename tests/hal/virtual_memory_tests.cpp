#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

#include "ogplay/hal/virtual_memory.h"

TEST_CASE("host virtual memory reserves commits protects and decommits pages") {
    auto memory = ogplay::hal::ReserveVirtualMemory(64U * 1024U);
    REQUIRE(memory->Base() != nullptr);
    REQUIRE(memory->PageSize() != 0);
    CHECK(memory->Size() == 64U * 1024U);
    CHECK((memory->PageSize() & (memory->PageSize() - 1U)) == 0);

    const auto page = memory->PageSize();
    memory->Commit(page, page,
                   ogplay::hal::MemoryProtection::read |
                       ogplay::hal::MemoryProtection::write);
    auto* const bytes = memory->Base() + static_cast<std::size_t>(page);
    bytes[0] = std::byte{0x5a};
    CHECK(bytes[0] == std::byte{0x5a});
    memory->Protect(page, page, ogplay::hal::MemoryProtection::read);
    CHECK(bytes[0] == std::byte{0x5a});
    memory->Decommit(page, page);

    memory->Commit(page, page,
                   ogplay::hal::MemoryProtection::read |
                       ogplay::hal::MemoryProtection::write);
    CHECK(bytes[0] == std::byte{});
    memory->Decommit(page, page);
}

TEST_CASE("host virtual memory rejects invalid ranges and write-only pages") {
    CHECK_THROWS_AS(static_cast<void>(ogplay::hal::ReserveVirtualMemory(0)),
                    std::invalid_argument);
    auto memory = ogplay::hal::ReserveVirtualMemory(64U * 1024U);
    const auto page = memory->PageSize();
    CHECK_THROWS_AS(memory->Commit(1, page, ogplay::hal::MemoryProtection::read),
                    std::invalid_argument);
    CHECK_THROWS_AS(memory->Commit(0, page, ogplay::hal::MemoryProtection::write),
                    std::invalid_argument);
    CHECK_THROWS_AS(memory->Commit(memory->Size(), page,
                                   ogplay::hal::MemoryProtection::read),
                    std::invalid_argument);
    CHECK_THROWS_AS(memory->ResetToZero(1, page), std::invalid_argument);
    CHECK_THROWS_AS(memory->ResetToZero(0, 0), std::invalid_argument);
    CHECK_THROWS_AS(memory->ResetToZero(0, page - 1), std::invalid_argument);
    CHECK_THROWS_AS(memory->ResetToZero(memory->Size(), page), std::invalid_argument);
}

TEST_CASE("host zero reset preserves addresses read write access and neighboring pages") {
    using namespace ogplay::hal;
    auto memory = ReserveVirtualMemory(256U * 1024U);
    const auto page = memory->PageSize();
    REQUIRE(memory->Size() >= 4 * page);
    memory->Commit(0, 4 * page, MemoryProtection::read | MemoryProtection::write);
    auto* const base = memory->Base();
    std::fill_n(base, static_cast<std::size_t>(4 * page), std::byte{0x5a});

    for (int i = 0; i < 2; ++i) {
        memory->ResetToZero(page, 2 * page);
        CHECK(memory->Base() == base);
        CHECK(std::all_of(base + page, base + 3 * page, [](const auto byte) { return byte == std::byte{}; }));
        CHECK(std::all_of(base, base + page, [](const auto byte) { return byte == std::byte{0x5a}; }));
        CHECK(std::all_of(base + 3 * page, base + 4 * page, [](const auto byte) { return byte == std::byte{0x5a}; }));
        std::fill_n(base + page, static_cast<std::size_t>(2 * page), std::byte{0x7b});
        CHECK(base[page] == std::byte{0x7b});
        CHECK(base[3 * page - 1] == std::byte{0x7b});
    }
}
