#include <doctest/doctest.h>

#include <span>
#include <string_view>

#include <algorithm>
#include <bit>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "ogplay/runtime/common/guest_address_layout.h"
#include "ogplay/runtime/syscall/syscall.h"

TEST_CASE("Android memory syscalls map protect unmap and grow brk safely") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 192;
    frame.arguments[1] = 5000;
    frame.arguments[2] = 3;
    frame.arguments[3] = 0x22;
    frame.arguments[4] = UINT32_MAX;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffe000U);
    const std::array marker{std::byte{0x5a}};
    CHECK_NOTHROW(memory.Write(ogplay::memory::GuestAddress{0xb6ffe000}, marker));

    frame.number = 125;
    frame.arguments[0] = 0xb6ffe000;
    frame.arguments[1] = 5000;
    frame.arguments[2] = 5;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK_THROWS_AS(memory.Write(ogplay::memory::GuestAddress{0xb6ffe000}, marker), ogplay::memory::MemoryFault);
    frame.arguments[2] = 6;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK_NOTHROW(memory.Write(ogplay::memory::GuestAddress{0xb6ffe000}, marker));
    std::array<std::byte, 1> fetched{};
    CHECK_NOTHROW(memory.Fetch(ogplay::memory::GuestAddress{0xb6ffe000}, fetched));

    frame.number = 91;
    frame.arguments[0] = 0xb6ffe000;
    frame.arguments[1] = 5000;
    CHECK(dispatcher.Dispatch(frame) == 0);
    std::array<std::byte, 1> output{};
    CHECK_THROWS_AS(memory.Read(ogplay::memory::GuestAddress{0xb6ffe000}, output), ogplay::memory::MemoryFault);

    frame.number = 45;
    frame.arguments[0] = 0;
    CHECK(dispatcher.Dispatch(frame) == 0x50000000);
    frame.arguments[0] = 0x50001010;
    CHECK(dispatcher.Dispatch(frame) == 0x50001010);
    CHECK_NOTHROW(memory.Write(ogplay::memory::GuestAddress{0x50000000}, marker));
}

TEST_CASE("Android mmap avoids occupied regions and reuses released space") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    memory.Map({ogplay::memory::GuestAddress{0xb6ffe000}, 4096}, ogplay::memory::PageProtection::none);
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    frame.arguments = {0, 8192, 3, 0x22, 0xffffffff, 0};
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffc000U);
    frame.arguments[2] = 8;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[2] = 3;
    frame.arguments[1] = 4096;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6fff000U);
    frame.number = 91;
    frame.arguments[0] = 0xb6ffc000;
    frame.arguments[1] = 8192;
    CHECK(dispatcher.Dispatch(frame) == 0);
    frame.number = 192;
    frame.arguments[0] = 0;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffc000U);
    frame.arguments[1] = 0xa0001000;
    CHECK(dispatcher.Dispatch(frame) == -12);
    frame.arguments[1] = 4096;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb6ffb000U);
}

TEST_CASE("legacy mmap layout places mappings bottom-up from TASK_UNMAPPED_BASE") {
    using namespace ogplay::memory;
    using ogplay::runtime::GuestMmapLayout;
    using ogplay::runtime::SelectGuestMmapLayout;
    CHECK(SelectGuestMmapLayout(0) == GuestMmapLayout::top_down);
    CHECK(SelectGuestMmapLayout(1) == GuestMmapLayout::legacy);
    CHECK(SelectGuestMmapLayout(13) == GuestMmapLayout::legacy);
    CHECK(SelectGuestMmapLayout(14) == GuestMmapLayout::top_down);

    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    for (const auto& window : ogplay::runtime::guest_layout::kReservedWindows)
        memory.ReserveWindow(window);
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory, GuestMmapLayout::legacy);
    ogplay::runtime::A32SyscallFrame frame{};
    const auto call = [&](const std::uint32_t number, const std::array<std::uint32_t, 6>& arguments) {
        frame.number = number;
        std::ranges::copy(arguments, frame.arguments.begin());
        return dispatcher.Dispatch(frame);
    };
    const auto map = [&](const std::uint32_t size) { return call(192, {0, size, 3, 0x22, UINT32_MAX, 0}); };
    CHECK(map(5000) == 0x40000000);
    CHECK(map(4096) == 0x40002000);
    CHECK(call(91, {0x40000000, 8192, 0, 0, 0, 0}) == 0);
    CHECK(map(4096) == 0x40000000);
    // Growth blocked by the brk window relocates to the lowest hole that fits.
    CHECK(call(192, {0x4ffff000, 4096, 3, 0x32, UINT32_MAX, 0}) == 0x4ffff000);
    memory.Write32(GuestAddress{0x4ffff000}, 42);
    CHECK(call(163, {0x4ffff000, 4096, 8192, 1, 0, 0}) == 0x40003000);
    CHECK(memory.Read32(GuestAddress{0x40003000}) == 42);
    // Sizes no hole below 2 GiB can hold continue above the host window; there is no 4 GiB fallback.
    CHECK(std::bit_cast<std::uint32_t>(map(0x20000000)) == 0x7f000000U);
    CHECK(map(0x40000000) == -12);
    CHECK(ledger.Unimplemented().empty());
}

TEST_CASE("Android anonymous private mmap2 ignores page offset after overflow checking") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    frame.arguments = {0, 0xee58, 7, 0x22, UINT32_MAX, 0x28};
    const auto mapped = std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame));
    REQUIRE(mapped >= 0x60000000U);
    REQUIRE(mapped < 0xb7000000U);
    CHECK(mapped % 4096 == 0);
    std::vector<std::byte> contents(0xf000);
    memory.Read(GuestAddress{mapped}, contents);
    CHECK(std::ranges::all_of(contents, [](auto byte) { return byte == std::byte{}; }));
    memory.Write32(GuestAddress{mapped}, 0x12345678);
    CHECK(memory.Read32(GuestAddress{mapped}) == 0x12345678);
    frame.arguments[3] = 0x21;  // Shared anonymous mappings ignore it too.
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == mapped - 0xf000U);
    frame.arguments[3] = 0x22;
    frame.arguments[5] = UINT32_MAX - 14U;
    CHECK(dispatcher.Dispatch(frame) == -75);
}

TEST_CASE("SBX-15 mmap fixed anonymously replaces reserved BSS pages") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    const GuestAddress base{0x61000000};
    const auto target = base.Add(3 * 4096);
    constexpr std::uint32_t rounded = 0x1f000;
    memory.Map({base, 40 * 4096}, PageProtection::read | PageProtection::write | PageProtection::execute);
    std::vector<std::byte> marker(rounded, std::byte{0x5a});
    memory.Write(target, marker);
    memory.Write32(target.Subtract(4096), 0x12345678);
    memory.Write32(target.Add(rounded), 0x87654321);
    // A hole inside the reserved segment must also become a fresh mapping.
    memory.Unmap({target.Add(4 * 4096), 4096});
    const auto generation = memory.TrySnapshot()->generation;
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    frame.arguments = {target.Value(), 0x1ef54, 3, 0x32, UINT32_MAX, 0};
    CHECK(dispatcher.Dispatch(frame) == static_cast<std::int32_t>(target.Value()));
    memory.Read(target, marker);
    CHECK(std::all_of(marker.begin(), marker.end(), [](const auto byte) { return byte == std::byte{}; }));
    CHECK(memory.Read32(target.Subtract(4096)) == 0x12345678);
    CHECK(memory.Read32(target.Add(rounded)) == 0x87654321);
    CHECK(memory.TrySnapshot()->generation == generation + 1);
    CHECK_THROWS_AS(memory.Fetch(target, std::span{marker}.first(1)), MemoryFault);
    CHECK((*memory.DirectPageTable())[target.Value() >> kGuestPageBits] != nullptr);
    memory.Write32(target, 123);
    frame.arguments[2] = 1;
    CHECK(dispatcher.Dispatch(frame) == static_cast<std::int32_t>(target.Value()));
    CHECK(memory.Read32(target) == 0);
    CHECK_THROWS_AS(memory.Write32(target, 123), MemoryFault);
}

TEST_CASE("SBX-15 mmap fixed errors preserve mappings and the last page is valid") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    memory.Map({GuestAddress{0x61000000}, 8192}, PageProtection::read | PageProtection::write);
    memory.Write32(GuestAddress{0x61000000}, 0x12345678);
    const auto before = memory.TrySnapshot();
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    const decltype(frame.arguments) valid{0x61000000, 4096, 3, 0x32, UINT32_MAX, 0};
    frame.arguments = valid;
    frame.arguments[0] += 1;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments = valid;
    frame.arguments[1] = 0;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments = valid;
    frame.arguments[2] = 8;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments = valid;
    frame.arguments[3] = 0x12;
    CHECK(dispatcher.Dispatch(frame) == -9);
    CHECK(ledger.Unimplemented().empty());
    frame.arguments = valid;
    frame.arguments[3] = 0x132;  // MAP_GROWSDOWN remains unsupported.
    CHECK(dispatcher.Dispatch(frame) == -38);
    REQUIRE(ledger.Unimplemented().size() == 1);
    CHECK(ledger.Unimplemented()[0].id == "syscall.mmap2");
    frame.arguments = valid;
    frame.arguments[0] = 0xf000;
    CHECK(dispatcher.Dispatch(frame) == -1);
    frame.arguments = valid;
    frame.arguments[0] = 0xfffff000;
    frame.arguments[1] = 8192;
    CHECK(dispatcher.Dispatch(frame) == -12);
    frame.arguments = valid;
    frame.arguments[1] = UINT32_MAX;
    CHECK(dispatcher.Dispatch(frame) == -12);
    CHECK(memory.Read32(GuestAddress{0x61000000}) == 0x12345678);
    CHECK(memory.TrySnapshot()->generation == before->generation);
    CHECK(memory.TrySnapshot()->pages_by_protection == before->pages_by_protection);
    frame.arguments = valid;
    frame.arguments[0] = 0xfffff000;
    frame.arguments[5] = 1;  // Private anonymous mappings ignore nonzero offsets.
    CHECK(dispatcher.Dispatch(frame) == std::bit_cast<std::int32_t>(0xfffff000U));
    CHECK(memory.Read8(GuestAddress{0xffffffff}) == 0);
}

TEST_CASE("Android madvise validates hints and discards anonymous pages regardless of protection") {
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    ogplay::memory::AddressSpace memory;
    const ogplay::memory::GuestAddress page{0x12000U};
    memory.Map({page, memory.PageSize()}, ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    const std::array marker{std::byte{0x5a}, std::byte{0x6b}};
    memory.Write(page.Add(32), marker);
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);

    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 220;
    frame.thread_id = 71;
    frame.arguments[0] = page.Value();
    frame.arguments[1] = static_cast<std::uint32_t>(memory.PageSize());
    frame.arguments[2] = 12;
    CHECK(dispatcher.Dispatch(frame) == 0);
    frame.arguments[2] = 4;
    CHECK(dispatcher.Dispatch(frame) == 0);
    std::array<std::byte, 2> discarded{};
    memory.Read(page.Add(32), discarded);
    CHECK(discarded == std::array<std::byte, 2>{});

    memory.Write(page.Add(32), marker);
    frame.number = 125;
    frame.arguments[2] = 0;
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    CHECK_THROWS_AS(memory.Write(page.Add(32), marker), ogplay::memory::MemoryFault);
    frame.number = 220;
    for (const auto advice : {0U, 12U, 4U}) {
        INFO(advice);
        frame.arguments[2] = advice;
        CHECK(dispatcher.Dispatch(frame) == 0);
    }
    CHECK_THROWS_AS(memory.Read(page.Add(32), discarded), ogplay::memory::MemoryFault);
    frame.number = 125;
    frame.arguments[2] = 3;
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    memory.Read(page.Add(32), discarded);
    CHECK(discarded == std::array<std::byte, 2>{});
    frame.number = 220;
    frame.arguments[2] = 4;

    frame.arguments[0] = page.Value() + 1U;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[0] = 0x22000U;
    CHECK(dispatcher.Dispatch(frame) == -12);
    frame.arguments[0] = page.Value();
    frame.arguments[1] = 0;
    CHECK(dispatcher.Dispatch(frame) == -22);
    frame.arguments[1] = 1;
    frame.arguments[2] = 16;
    CHECK(dispatcher.Dispatch(frame) == -22);

    frame.number = 125;
    frame.arguments[0] = page.Value();
    frame.arguments[1] = static_cast<std::uint32_t>(memory.PageSize());
    frame.arguments[2] = 0;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK_THROWS_AS(memory.Read(page, discarded), ogplay::memory::MemoryFault);

    std::string denied_operation;
    auto owner = memory.RegisterProtectedOwner([&](std::string_view operation) { denied_operation = operation; });
    const auto protected_page =
        memory.MapProtectedAnywhere(owner, {ogplay::memory::GuestAddress{0x30000U}, 0x10000}, 4096);
    memory.Write(protected_page, marker);
    frame.number = 220;
    frame.arguments[0] = protected_page.Value();
    frame.arguments[2] = 0;
    CHECK(dispatcher.Dispatch(frame) == 0);
    frame.arguments[2] = 4;
    CHECK(dispatcher.Dispatch(frame) == -1);
    CHECK(denied_operation == "madvise");
    memory.Read(protected_page, discarded);
    CHECK(discarded == marker);
}

TEST_CASE("Android MADV_DONTNEED zeroes host pages and partial ends without touching neighboring guest mappings") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    const GuestAddress base{0x10000};
    const auto page = memory.PageSize();
    const auto size = 128U * 1024U + 4 * memory.BackingPageSize();
    const auto rw = PageProtection::read | PageProtection::write;
    memory.Map({base, page}, rw);
    memory.Map({base.Add(page), size - 2 * page}, rw);
    memory.Map({base.Add(size - page), page}, rw);
    const std::vector marker(static_cast<std::size_t>(size), std::byte{0x5a});
    memory.Write(base, marker);
    memory.Protect({base.Add(page), page}, PageProtection::none);
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = 220;
    frame.arguments[0] = base.Add(page).Value();
    frame.arguments[1] = static_cast<std::uint32_t>(size - 2 * page);
    frame.arguments[2] = 4;
    REQUIRE(dispatcher.Dispatch(frame) == 0);
    CHECK_THROWS_AS(static_cast<void>(memory.Read8(base.Add(page))), MemoryFault);
    std::vector<std::byte> output(static_cast<std::size_t>(size));
    memory.ReadMapped(base, output);
    CHECK(std::equal(output.begin(), output.begin() + static_cast<std::ptrdiff_t>(page), marker.begin()));
    CHECK(std::all_of(output.begin() + static_cast<std::ptrdiff_t>(page),
                      output.end() - static_cast<std::ptrdiff_t>(page),
                      [](const auto byte) { return byte == std::byte{}; }));
    CHECK(std::equal(output.end() - static_cast<std::ptrdiff_t>(page), output.end(), marker.begin()));
}

TEST_CASE("Android shared anonymous mmap behaves as API 19 shmem within the process") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    const auto& api = dispatcher.memory_mappings;
    // Apportable libobjc trampolines: mmap(0, n, RWX, MAP_SHARED|MAP_ANONYMOUS, -1, off); Linux ignores off.
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    frame.arguments = {0, 3 * 4096, 7, 0x21, UINT32_MAX, 5};
    const auto mapped = std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame));
    REQUIRE(mapped == 0xb6ffd000U);
    const GuestAddress address{mapped};
    memory.Write32(address, 0xe12fff1eU);
    memory.Write32(address.Add(8192), 0x11223344U);
    std::array<std::byte, 4> code{};
    CHECK_NOTHROW(memory.Fetch(address, code));
    auto files = api.describe();
    REQUIRE(files.size() == 1);
    CHECK(files[0].range == GuestRange{address, 3 * 4096});
    CHECK(files[0].path == "/dev/zero (deleted)");
    CHECK(files[0].offset == 0);
    CHECK(files[0].device == 4);
    CHECK(files[0].inode != 0);
    CHECK(files[0].shared);

    // MADV_DONTNEED zeroes the private neighbour but shmem refaults its bytes.
    frame.arguments = {0, 4096, 3, 0x22, UINT32_MAX, 0};
    const auto private_page = std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame));
    REQUIRE(private_page == 0xb6ffc000U);
    memory.Write32(GuestAddress{private_page}, 0x55U);
    frame.number = 220;
    frame.arguments = {private_page, 4 * 4096, 4, 0, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK(memory.Read32(GuestAddress{private_page}) == 0);
    CHECK(memory.Read32(address) == 0xe12fff1eU);
    CHECK(memory.Read32(address.Add(8192)) == 0x11223344U);

    // Unlike file mappings, shmem may drop and regain execute.
    frame.number = 125;
    frame.arguments = {mapped, 4096, 3, 0, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK_THROWS_AS(memory.Fetch(address, code), MemoryFault);
    frame.arguments[2] = 7;
    CHECK(dispatcher.Dispatch(frame) == 0);
    CHECK_NOTHROW(memory.Fetch(address, code));
    frame.number = 144;
    frame.arguments = {mapped, 3 * 4096, 4, 0, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == 0);

    // A partial munmap splits the object view and advances its offset.
    REQUIRE(api.unmap(address.Add(4096), 4096) == 0);
    files = api.describe();
    REQUIRE(files.size() == 2);
    CHECK(files[1].range == GuestRange{address.Add(8192), 4096});
    CHECK(files[1].offset == 8192);
    CHECK(files[1].inode == files[0].inode);
    // Each mmap creates its own object.
    frame.number = 192;
    frame.arguments = {0, 4096, 3, 0x21, UINT32_MAX, 0};
    REQUIRE(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == mapped + 4096U);  // The hole.
    files = api.describe();
    REQUIRE(files.size() == 3);
    CHECK(files[0].inode != files[1].inode);
    CHECK(files[0].path == "/dev/zero (deleted)");
    CHECK(ledger.Unimplemented().empty());
}

TEST_CASE("Android mmap placement skips host windows and fixed rejection preserves every page") {
    using namespace ogplay;
    base::CapabilityLedger ledger;
    auto dispatcher = runtime::CreateAndroidArmSyscallDispatcher(ledger);
    memory::AddressSpace space;
    for (const auto& window : runtime::guest_layout::kReservedWindows)
        space.ReserveWindow(window);
    runtime::BindAndroidMemorySyscalls(dispatcher, space);
    runtime::A32SyscallFrame frame;
    frame.number = 192;
    frame.arguments = {0, 0x01000000U, 0, 0x22, 0xffffffffU, 0};
    // Top-down placement fills [0x7f000000, 0xb7000000), skips the host window, then falls back above mmap_base.
    for (std::uint32_t top = 0xb7000000U; top != 0x7f000000U; top -= 0x01000000U)
        REQUIRE(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == top - 0x01000000U);
    for (std::uint32_t top = 0x6a000000U; top != 0x60000000U; top -= 0x01000000U)
        REQUIRE(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == top - 0x01000000U);
    frame.arguments[1] = 4096;
    CHECK(std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame)) == 0xb7000000U);
    const auto rw = memory::PageProtection::read | memory::PageProtection::write;
    const memory::GuestAddress edge{0x6a000000U};
    space.Map({edge, 4096}, rw);
    space.Write32(edge, 0x12345678);
    space.Protect({edge.Subtract(4096), 4096}, rw);
    space.Write32(edge.Subtract(4096), 0x87654321);
    const auto before = space.TrySnapshot()->generation;
    frame.arguments = {edge.Value() - 4096U, 8192, 3, 0x32, 0xffffffffU, 0};
    CHECK(dispatcher.Dispatch(frame) == -12);  // even a partial intersection rejects the whole request
    CHECK(space.TrySnapshot()->generation == before);
    CHECK(space.Read32(edge) == 0x12345678);
    CHECK(space.Read32(edge.Subtract(4096)) == 0x87654321);
    frame.arguments = {0x6a10d000U, 4096, 3, 0x32, 0xffffffffU, 0};
    CHECK(dispatcher.Dispatch(frame) == -12);
    frame.arguments[3] = 0x12;  // file-backed MAP_FIXED also rejects before resolving its fd
    CHECK(dispatcher.Dispatch(frame) == -12);
    CHECK_THROWS_AS(space.ValidateMapped({memory::GuestAddress{0x6a10d000U}, 4096}), memory::MemoryFault);
    CHECK(std::ranges::any_of(ledger.Unimplemented(),
                              [](const auto& hit) { return hit.id == "memory.map_fixed_reserved_window"; }));
    frame.number = 45;  // brk owns its explicit Map inside the separate reserved window
    frame.arguments = {0x50001000U};
    CHECK(dispatcher.Dispatch(frame) == 0x50001000U);
    space.Write32(memory::GuestAddress{0x50000000}, 42);
    CHECK(space.Read32(memory::GuestAddress{0x50000000}) == 42);
}

TEST_CASE("Android mremap shrink equal and in-place growth follow Linux 3.4") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    const auto rw = PageProtection::read | PageProtection::write;
    const GuestAddress base{0x61000000};
    memory.Map({base, 3 * 4096}, rw);
    memory.Write32(base, 42);
    memory.Protect({base, 3 * 4096}, PageProtection::read);
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 163;
    frame.arguments = {base.Value(), 3 * 4096, 4097, 0, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == 0x61000000);
    CHECK_THROWS_AS(memory.ValidateMapped({base.Add(8192), 4096}), MemoryFault);
    frame.arguments = {base.Value(), 8192, 8192, 0, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == 0x61000000);
    frame.arguments[2] = 4 * 4096;
    REQUIRE(dispatcher.Dispatch(frame) == 0x61000000);
    CHECK(memory.Read32(base) == 42);
    std::array<std::byte, 8192> bytes{};
    memory.Read(base.Add(8192), bytes);
    CHECK(bytes == std::array<std::byte, 8192>{});
    CHECK_THROWS_AS(memory.Write32(base.Add(8192), 7), MemoryFault);
    CHECK(ledger.Unimplemented().empty());
    // Shrinking/equal paths do not validate the old VMA; holes are munmap no-ops.
    frame.arguments = {0x62000000, 8192, 4096, 0, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == 0x62000000);
    frame.arguments[1] = 4096;
    CHECK(dispatcher.Dispatch(frame) == 0x62000000);
    memory.Map({GuestAddress{0x62001000}, 4096}, rw);
    frame.arguments[1] = 3 * 4096;
    CHECK(dispatcher.Dispatch(frame) == 0x62000000);
    CHECK_THROWS_AS(memory.ValidateMapped({GuestAddress{0x62001000}, 4096}), MemoryFault);
}

TEST_CASE("Android mremap moves anonymous VMA portions and respects blocked growth") {
    using namespace ogplay::memory;
    for (const auto maymove : {false, true}) {
        ogplay::base::CapabilityLedger ledger;
        auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
        AddressSpace memory;
        ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
        const auto rw = PageProtection::read | PageProtection::write;
        const GuestAddress base{0x61000000};
        memory.Map({base, 3 * 4096}, rw);
        memory.Write32(base, 11);
        memory.Write32(base.Add(4096), 22);
        memory.Write32(base.Add(8192), 33);
        const auto generation = memory.TrySnapshot()->generation;
        ogplay::runtime::A32SyscallFrame frame{};
        frame.number = 163;
        // Middle of a VMA: only this one page moves, neighbors remain.
        frame.arguments = {base.Add(4096).Value(), 4096, 8192, maymove ? 1U : 0U, 0, 0};
        const auto result = dispatcher.Dispatch(frame);
        if (!maymove) {
            CHECK(result == -12);
            CHECK(memory.Read32(base.Add(4096)) == 22);
            CHECK(memory.TrySnapshot()->generation == generation);
        } else {
            const GuestAddress moved{std::bit_cast<std::uint32_t>(result)};
            CHECK(ogplay::runtime::guest_layout::kMmapArea.Contains(GuestRange{moved, 8192}));
            CHECK(memory.Read32(moved) == 22);
            CHECK(memory.Read32(moved.Add(4096)) == 0);
            CHECK_THROWS_AS(memory.ValidateMapped({base.Add(4096), 4096}), MemoryFault);
        }
        CHECK(memory.Read32(base) == 11);
        CHECK(memory.Read32(base.Add(8192)) == 33);
        CHECK(ledger.Unimplemented().empty());
    }
}

TEST_CASE("Android mremap fixed validates before replacing and handles shrinking tails") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    const auto rw = PageProtection::read | PageProtection::write;
    const GuestAddress source{0x61000000}, target{0x62000000};
    memory.Map({source, 8192}, rw);
    memory.Write32(source, 42);
    memory.Protect({source, 4096}, PageProtection::none);
    memory.Map({target, 8192}, rw);
    memory.Write32(target, 77);
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 163;
    const decltype(frame.arguments) valid{source.Value(), 8192, 4096, 3, target.Value(), 0};
    for (const auto args : {decltype(frame.arguments){source.Value(), 8192, 8192, 3, source.Add(4096).Value(), 0},
                            decltype(frame.arguments){source.Value(), 4096, 8192, 3, source.Subtract(4096).Value(), 0},
                            decltype(frame.arguments){source.Value(), 8192, 4096, 3, target.Add(1).Value(), 0},
                            decltype(frame.arguments){source.Value(), 8192, 4096, 2, target.Value(), 0},
                            decltype(frame.arguments){source.Value(), 8192, 8192, 3, 0xfffff000, 0},
                            decltype(frame.arguments){source.Add(0x10000).Value(), 8192, 4096, 3, target.Value(), 0}}) {
        const auto generation = memory.TrySnapshot()->generation;
        frame.arguments = args;
        CHECK(dispatcher.Dispatch(frame) == (args[0] == source.Add(0x10000).Value() ? -14 : -22));
        CHECK(memory.Read32(target) == 77);
        CHECK(memory.TrySnapshot()->generation == generation);
    }
    frame.arguments = valid;
    REQUIRE(dispatcher.Dispatch(frame) == 0x62000000);
    CHECK_THROWS_AS(memory.Read32(target), MemoryFault);
    std::array<std::byte, 4> bytes{};
    memory.ReadMapped(target, bytes);
    CHECK(bytes[0] == std::byte{42});
    CHECK(memory.Read32(target.Add(4096)) == 0);  // Outside target preserved.
    CHECK_THROWS_AS(memory.ValidateMapped({source, 8192}), MemoryFault);
    // FIXED shrink validates only the retained prefix, then unmaps tail holes/other VMAs.
    memory.Map({source, 4096}, rw);
    memory.Map({source.Add(8192), 4096}, PageProtection::read);
    frame.arguments = {source.Value(), 3 * 4096, 4096, 3, 0xfffff000, 0};
    CHECK(dispatcher.Dispatch(frame) == std::bit_cast<std::int32_t>(0xfffff000U));
    CHECK_THROWS_AS(memory.ValidateMapped({source.Add(8192), 4096}), MemoryFault);
}

TEST_CASE("Android mremap rejects parameters and VMA boundary violations") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    const auto rw = PageProtection::read | PageProtection::write;
    const GuestAddress source{0x61000000};
    memory.Map({source, 8192}, rw);
    memory.Protect({source.Add(4096), 4096}, PageProtection::read);
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 163;
    for (const auto args : {decltype(frame.arguments){source.Value(), 4096, 8192, 4, 0, 0},
                            decltype(frame.arguments){source.Add(1).Value(), 4096, 8192, 1, 0, 0},
                            decltype(frame.arguments){source.Value(), 4096, 0, 1, 0, 0},
                            decltype(frame.arguments){source.Value(), 4096, UINT32_MAX, 1, 0, 0}}) {
        frame.arguments = args;
        CHECK(dispatcher.Dispatch(frame) == -22);
    }
    frame.arguments = {0x62000000, 4096, 8192, 1, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == -14);
    frame.arguments = {source.Value(), 8192, 3 * 4096, 1, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == -14);
    frame.arguments = {source.Value(), 0, 8192, 1, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == -38);
    REQUIRE(ledger.Unimplemented().size() == 1);
    CHECK(ledger.Unimplemented()[0].id == "syscall.mremap.duplicate");
}

TEST_CASE("Android mremap respects provider and reserved window policies") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    const auto rw = PageProtection::read | PageProtection::write;
    const GuestAddress source{0x61000000};
    memory.Map({source, 4096}, rw);
    memory.Write32(source, 42);
    memory.ReserveWindow({source.Add(4096), 8192});
    auto owner = memory.RegisterProtectedOwner([](std::string_view) {});
    const auto protected_page = memory.MapProtectedAnywhere(owner, {GuestAddress{0x63000000}, 0x10000}, 4096);
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 163;
    for (const auto args : {decltype(frame.arguments){protected_page.Value(), 4096, 8192, 1, 0, 0},
                            decltype(frame.arguments){protected_page.Value(), 4096, 4096, 0, 0, 0},
                            decltype(frame.arguments){source.Value(), 4096, 8192, 3, protected_page.Value(), 0},
                            decltype(frame.arguments){source.Value(), 4096, 8192, 3, 0xf000, 0}}) {
        frame.arguments = args;
        CHECK(dispatcher.Dispatch(frame) == -1);
    }
    frame.arguments = {source.Value(), 4096, 8192, 3, source.Add(4096).Value(), 0};
    CHECK(dispatcher.Dispatch(frame) == -12);
    REQUIRE(ledger.Unimplemented().size() == 1);
    CHECK(ledger.Unimplemented()[0].id == "memory.map_fixed_reserved_window");
    frame.arguments = {source.Value(), 4096, 8192, 0, 0, 0};
    CHECK(dispatcher.Dispatch(frame) == -12);
    frame.arguments[3] = 1;
    const auto moved = std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame));
    REQUIRE(moved >= 0x60000000U);
    REQUIRE(moved < 0xb7000000U);
    CHECK(memory.Read32(GuestAddress{moved}) == 42);
    CHECK_THROWS_AS(memory.ValidateMapped({source.Add(4096), 4096}), MemoryFault);
}

TEST_CASE("Android mremap file and shmem boundaries shrink and unsupported move accounting") {
    using namespace ogplay::memory;
    for (const auto kind : {0U, 1U, 2U, 3U}) {  // private file, shared R, shared RW, shmem
        ogplay::base::CapabilityLedger ledger;
        auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
        AddressSpace memory;
        ogplay::runtime::VirtualFileSystem vfs;
        vfs.PutFile("/mapped", std::vector<std::byte>(3 * 4096, std::byte{0x5a}), true);
        const auto fd = vfs.Open("/mapped", {.read = true, .write = kind == 2});
        ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
        ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
        ogplay::runtime::A32SyscallFrame frame{};
        frame.number = 192;
        frame.arguments = {0x61000000,
                           3 * 4096,
                           kind == 2 ? 3U : 1U,
                           kind == 3   ? 0x31U
                           : kind == 0 ? 0x12U
                                       : 0x11U,
                           static_cast<std::uint32_t>(fd),
                           0};
        REQUIRE(dispatcher.Dispatch(frame) == 0x61000000);
        const auto before = memory.TrySnapshot()->generation;
        frame.number = 163;
        frame.arguments = {0x61000000, 3 * 4096, 4 * 4096, 1, 0, 0};
        CHECK(dispatcher.Dispatch(frame) == -38);
        frame.arguments = {0x61000000, 3 * 4096, 4096, 3, 0x62000000, 0};
        CHECK(dispatcher.Dispatch(frame) == -38);
        REQUIRE(ledger.Unimplemented().size() == 1);
        CHECK(ledger.Unimplemented()[0].id == (kind == 3 ? "syscall.mremap.shmem" : "syscall.mremap.file"));
        CHECK(memory.TrySnapshot()->generation == before);
        // A single protection run cannot cross distinct file/anonymous records.
        const auto rw = PageProtection::read | PageProtection::write;
        memory.Map({GuestAddress{0x60fff000}, 4096}, kind == 2 ? rw : PageProtection::read);
        frame.arguments = {0x60fff000, 8192, 3 * 4096, 1, 0, 0};
        CHECK(dispatcher.Dispatch(frame) == -14);
        if (kind == 2) memory.Write8(GuestAddress{0x61002000}, 0x77);
        frame.arguments = {0x61000000, 3 * 4096, 4096, 0, 0, 0};
        CHECK(dispatcher.Dispatch(frame) == 0x61000000);
        CHECK_THROWS_AS(memory.ValidateMapped({GuestAddress{0x61001000}, 4096}), MemoryFault);
        REQUIRE(dispatcher.memory_mappings.describe().size() == 1);
        CHECK(dispatcher.memory_mappings.describe()[0].range.Size() == 4096);
        if (kind == 2) {
            std::array<std::byte, 1> byte{};
            REQUIRE(vfs.ReadAt(fd, 8192, byte) == 1);
            CHECK(byte[0] == std::byte{0x77});
        }
        frame.arguments[1] = 4096;
        CHECK(dispatcher.Dispatch(frame) == 0x61000000);
    }
}

TEST_CASE("Android mremap fixed anonymous growth writes back replaced shared files and splits records") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::VirtualFileSystem vfs;
    vfs.PutFile("/mapped", std::vector<std::byte>(4 * 4096), true);
    const auto fd = vfs.Open("/mapped", {.read = true, .write = true});
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
    const GuestAddress source{0x61000000}, target{0x62001000};
    memory.Map({source, 4096}, PageProtection::read | PageProtection::write);
    memory.Write32(source, 123);
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    frame.arguments = {target.Subtract(4096).Value(), 4 * 4096, 3, 0x11, static_cast<std::uint32_t>(fd), 0};
    REQUIRE(dispatcher.Dispatch(frame) == 0x62000000);
    memory.Write8(target, 0x77);
    frame.number = 163;
    frame.arguments = {source.Value(), 4096, 8192, 3, target.Value(), 0};
    REQUIRE(dispatcher.Dispatch(frame) == 0x62001000);
    CHECK(memory.Read32(target) == 123);
    CHECK(memory.Read32(target.Add(4096)) == 0);
    std::array<std::byte, 1> byte{};
    REQUIRE(vfs.ReadAt(fd, 4096, byte) == 1);
    CHECK(byte[0] == std::byte{0x77});
    const auto records = dispatcher.memory_mappings.describe();
    REQUIRE(records.size() == 2);
    CHECK(records[0].range == GuestRange{target.Subtract(4096), 4096});
    CHECK(records[1].range == GuestRange{target.Add(8192), 4096});
    CHECK(records[1].offset == 3 * 4096);
    CHECK_THROWS_AS(memory.ValidateMapped({source, 4096}), MemoryFault);
}

TEST_CASE("Android mremap dev zero private growth and mmap fallback use ordinary placement") {
    using namespace ogplay::memory;
    ogplay::base::CapabilityLedger ledger;
    auto dispatcher = ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger);
    AddressSpace memory;
    ogplay::runtime::VirtualFileSystem vfs;
    auto zero =
        vfs.RegisterCharacterDevice("/dev/zero", 0x105,
                                    [](std::span<std::byte> bytes) {
                                        std::ranges::fill(bytes, std::byte{});
                                        return bytes.size();
                                    },
                                    {.discard_writes = true, .zero_page_mapping = true, .seek_returns_zero = true});
    const auto fd = vfs.Open("/dev/zero", {.read = true});
    ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory);
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
    // A search wholly inside one window may allocate within it. Two windows
    // exclude the complete primary area from this broad search instead.
    memory.ReserveWindow({GuestAddress{0x60000000}, 0x20000000});
    memory.ReserveWindow({GuestAddress{0x80000000}, 0x37000000});
    ogplay::runtime::A32SyscallFrame frame{};
    frame.number = 192;
    frame.arguments = {0x61000000, 4096, 3, 0x12, static_cast<std::uint32_t>(fd), 0};
    REQUIRE(dispatcher.Dispatch(frame) == -12);  // Fixed mappings cannot enter the window.
    // Allocate source outside the mmap region and block growth.
    frame.arguments[0] = 0x40000000;
    REQUIRE(dispatcher.Dispatch(frame) == 0x40000000);
    memory.Write32(GuestAddress{0x40000000}, 321);
    frame.number = 163;
    frame.arguments = {0x40000000, 4096, 8192, 0, 0, 0};
    REQUIRE(dispatcher.Dispatch(frame) == 0x40000000);
    memory.Map({GuestAddress{0x40002000}, 4096}, PageProtection::none);
    frame.arguments = {0x40000000, 8192, 3 * 4096, 1, 0, 0};
    const auto moved = std::bit_cast<std::uint32_t>(dispatcher.Dispatch(frame));
    CHECK(moved == 0xb7000000U);
    CHECK(memory.Read32(GuestAddress{moved}) == 321);
    CHECK(memory.Read32(GuestAddress{moved}.Add(8192)) == 0);
}

namespace {
struct LockedMemorySyscalls final {
    ogplay::base::CapabilityLedger ledger;
    ogplay::runtime::A32SyscallDispatcher dispatcher{ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger)};
    ogplay::memory::AddressSpace memory;

    LockedMemorySyscalls() { ogplay::runtime::BindAndroidMemorySyscalls(dispatcher, memory); }

    std::int32_t Call(std::uint32_t number, std::array<std::uint32_t, 7> args = {}) {
        ogplay::runtime::A32SyscallFrame frame;
        frame.number = number;
        frame.arguments = args;
        frame.thread_id = 1;
        return dispatcher.Dispatch(frame);
    }

    void Map(std::uint32_t address, std::uint32_t pages) {
        memory.Map({ogplay::memory::GuestAddress{address}, pages * 4096U},
                   ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    }
};
}  // namespace

TEST_CASE("ARM mlock enforces page accounting alignment holes and munlockall") {
    LockedMemorySyscalls f;
    f.Map(0x61000000, 32);
    CHECK(f.Call(150, {0x61000001, 4095}) == 0);
    CHECK(f.Call(150, {0x61001000, 15 * 4096}) == 0);
    CHECK(f.Call(150, {0x61000000, 4096}) == -12);  // Pre-check does not discount already locked pages.
    CHECK(f.Call(150, {0x61010000, 4096}) == -12);
    CHECK(f.Call(151, {0x61000001, 4095}) == 0);
    CHECK(f.Call(150, {0x61010000, 4096}) == 0);
    CHECK(f.Call(153) == 0);
    CHECK(f.Call(150, {0x62000000, 4096}) == -12);
    CHECK(f.Call(151, {0x62000000, 4096}) == -12);
    CHECK(f.Call(150, {0x61000000, 17 * 4096}) == -12);
    CHECK(f.Call(150, {0x61000000, 16 * 4096}) == 0);
    CHECK(f.Call(91, {0x61000000, 4096}) == 0);
    CHECK(f.Call(150, {0x61010000, 4096}) == 0);       // munmap released one page of the limit.
    CHECK(f.Call(220, {0x61010000, 4096, 4}) == -22);  // VM_LOCKED cannot be discarded.
    CHECK(f.Call(153) == 0);
    CHECK(f.Call(220, {0x61010000, 4096, 4}) == 0);
    CHECK(f.Call(150, {0x62000000, 0}) == 0);
    CHECK(f.Call(151, {0xfffff000, 8192}) == -22);
    CHECK(f.ledger.Unimplemented().empty());
}

TEST_CASE("ARM mlockall distinguishes current limit failures from unsupported future mappings") {
    LockedMemorySyscalls f;
    f.Map(0x61000000, 32);
    CHECK(f.Call(152, {}) == -22);
    CHECK(f.Call(152, {4}) == -22);
    CHECK(f.Call(152, {1}) == -12);
    CHECK(f.Call(152, {3}) == -12);
    CHECK(f.ledger.Unimplemented().empty());
    CHECK(f.Call(152, {2}) == -38);
    REQUIRE(f.ledger.Unimplemented().size() == 1);
    CHECK(f.ledger.Unimplemented()[0].id == "syscall.mlockall.future");
    CHECK(f.Call(153) == 0);
    // The rejected FUTURE must not make later mappings consume the lock budget.
    CHECK(f.Call(192, {0x62000000, 32 * 4096, 3, 0x32, UINT32_MAX}) == 0x62000000);
    CHECK(f.Call(150, {0x61000000, 16 * 4096}) == 0);
}

TEST_CASE("ARM mlock synchronizes fixed replacement brk retirement and partial holes") {
    LockedMemorySyscalls f;
    f.Map(0x61000000, 32);
    CHECK(f.Call(150, {0x61000000, 16 * 4096}) == 0);
    CHECK(f.Call(192, {0x61000000, 4096, 3, 0x32, UINT32_MAX}) == 0x61000000);
    CHECK(f.Call(150, {0x61010000, 4096}) == 0);
    CHECK(f.Call(153) == 0);
    CHECK(f.Call(45, {0x50002000}) == 0x50002000);
    CHECK(f.Call(150, {0x50000000, 8192}) == 0);
    CHECK(f.Call(45, {0x50000000}) == 0x50000000);
    CHECK(f.Call(150, {0x61000000, 16 * 4096}) == 0);
    CHECK(f.Call(153) == 0);
    f.Map(0x63000000, 1);
    CHECK(f.Call(150, {0x63000000, 8192}) == -12);
    CHECK(f.Call(150, {0x61000000, 16 * 4096}) == -12);  // First page stayed locked before the hole.
    CHECK(f.Call(151, {0x63000000, 4096}) == 0);
    CHECK(f.Call(150, {0x61000000, 16 * 4096}) == 0);
}

TEST_CASE("ARM mremap carries VM_LOCKED across growth relocation shrink and VMA splits") {
    LockedMemorySyscalls f;
    using ogplay::memory::GuestAddress;
    f.Map(0x61000000, 16);
    CHECK(f.Call(150, {0x61000000, 16 * 4096}) == 0);
    CHECK(f.Call(163, {0x61000000, 16 * 4096, 17 * 4096, 1}) == -11);
    CHECK(f.Call(163, {0x61000000, 16 * 4096, 8192, 0}) == 0x61000000);
    CHECK(f.Call(163, {0x61000000, 8192, 3 * 4096, 0}) == 0x61000000);
    CHECK(f.Call(220, {0x61002000, 4096, 4}) == -22);  // Grown pages inherit VM_LOCKED.
    f.memory.Write32(GuestAddress{0x61000000}, 42);
    CHECK(f.Call(163, {0x61000000, 3 * 4096, 3 * 4096, 3, 0x62000000}) == 0x62000000);
    CHECK(f.memory.Read32(GuestAddress{0x62000000}) == 42);
    CHECK(f.Call(220, {0x62000000, 4096, 4}) == -22);
    CHECK(f.Call(163, {0x62000000, 3 * 4096, 17 * 4096, 1}) == -11);
    f.Map(0x63000000, 14);
    CHECK(f.Call(150, {0x63000000, 13 * 4096}) == 0);
    CHECK(f.Call(150, {0x6300d000, 4096}) == -12);  // Move did not lose or double count source locks.
    CHECK(f.Call(153) == 0);
    CHECK(f.Call(150, {0x63001000, 4096}) == 0);
    CHECK(f.Call(163, {0x63000000, 8192, 3 * 4096, 1}) == -14);  // VM_LOCKED split.
    CHECK(f.Call(163, {0x63001000, 8192, 3 * 4096, 1}) == -14);
    CHECK(f.Call(163, {0x63001000, 4096, 8192, 1}) == static_cast<std::int32_t>(0xb6ffe000U));
    CHECK(f.Call(220, {0xb6ffe000, 8192, 4}) == -22);  // Non-fixed move inherits both locks.
}

TEST_CASE("ARM mremap fixed accounts for retired destination locks before growth checks") {
    LockedMemorySyscalls f;
    f.Map(0x61000000, 8);
    f.Map(0x62000000, 8);
    CHECK(f.Call(150, {0x61000000, 8 * 4096}) == 0);
    CHECK(f.Call(150, {0x62000000, 8 * 4096}) == 0);
    CHECK(f.Call(163, {0x61000000, 8 * 4096, 16 * 4096, 3, 0x62000000}) == 0x62000000);
    CHECK(f.Call(220, {0x62000000, 16 * 4096, 4}) == -22);
    CHECK(f.Call(163, {0x62000000, 16 * 4096, 17 * 4096, 1}) == -11);
    CHECK(f.Call(153) == 0);
    CHECK(f.Call(220, {0x62000000, 16 * 4096, 4}) == 0);
}

TEST_CASE("ARM mlockall current locks a small address space without enabling future inheritance") {
    LockedMemorySyscalls f;
    f.Map(0x61000000, 2);
    CHECK(f.Call(152, {1}) == 0);
    CHECK(f.Call(220, {0x61000000, 4096, 4}) == -22);
    CHECK(f.Call(153) == 0);
    CHECK(f.Call(220, {0x61000000, 4096, 4}) == 0);
    CHECK(f.Call(152, {3}) == -38);
    CHECK(f.Call(220, {0x61000000, 4096, 4}) == 0);  // Rejected FUTURE left no partial CURRENT state.
}
