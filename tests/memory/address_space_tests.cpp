#include <doctest/doctest.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <thread>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ogplay/memory/address_space.h"

TEST_CASE("SBX-15 anonymous fixed replacement preserves neighbors across mappings and holes") {
    using namespace ogplay::memory;
    AddressSpace memory;
    constexpr std::uint64_t page = 4096;
    const GuestAddress base{0x10000};
    const auto rw = PageProtection::read | PageProtection::write;
    memory.Map({base, 2 * page}, rw);
    memory.Map({base.Add(3 * page), 3 * page}, rw);
    std::array<std::byte, page> marker;
    marker.fill(std::byte{0x5a});
    for (const auto i : {0U, 1U, 3U, 4U, 5U}) memory.Write(base.Add(i * page), marker);
    memory.Protect({base.Add(3 * page), page}, PageProtection::read | PageProtection::execute);
    memory.Protect({base.Add(4 * page), page}, PageProtection::none);
    const auto ticket = memory.PreflightWrite({base.Add(page), 1});
    auto* table = memory.DirectPageTable();
    const auto first_index = base.Value() >> kGuestPageBits;
    auto* neighbor = (*table)[first_index];
    const auto generation = memory.TrySnapshot()->generation;
    CHECK_THROWS_AS(memory.Map({base.Add(page), page}, rw), std::logic_error);

    memory.ReplaceAnonymous({base.Add(page), page}, PageProtection::read);
    std::array<std::byte, page> output;
    memory.Read(base.Add(page), output);
    CHECK(output == std::array<std::byte, page>{});
    memory.Read(base, output);
    CHECK(output == marker);
    memory.Read(base.Add(3 * page), output);
    CHECK(output == marker);
    CHECK((*table)[first_index] == neighbor);
    CHECK((*table)[first_index + 1] == nullptr);
    CHECK(memory.TrySnapshot()->generation == generation + 1);
    CHECK_THROWS_AS(memory.WritePrevalidated(ticket, std::span{marker}.first(1)), MemoryFault);
    CHECK_THROWS_AS(memory.Fetch(base.Add(page), output), MemoryFault);

    memory.ReplaceAnonymous({base.Add(page), 4 * page}, rw);
    for (std::uint64_t i = 1; i <= 4; ++i) {
        memory.Read(base.Add(i * page), output);
        CHECK(output == std::array<std::byte, page>{});
        CHECK((*table)[first_index + i] != nullptr);
    }
    for (const auto i : {0U, 5U}) {
        memory.Read(base.Add(i * page), output);
        CHECK(output == marker);
    }
    CHECK(memory.TrySnapshot()->generation == generation + 2);
    CHECK(memory.TrySnapshot()->pages_by_protection[3] == 6);
    CHECK_THROWS_AS(memory.Fetch(base.Add(3 * page), output), MemoryFault);
    CHECK_NOTHROW(memory.Write(base.Add(4 * page), marker));
}

TEST_CASE("SBX-15 anonymous fixed replacement validates before mutation") {
    using namespace ogplay::memory;
    AddressSpace memory;
    const GuestAddress base{0x10000};
    const auto rw = PageProtection::read | PageProtection::write;
    memory.Map({base, 8192}, rw);
    memory.Write32(base, 0x12345678);
    const auto before = memory.TrySnapshot();
    CHECK_THROWS_AS(memory.ReplaceAnonymous({base.Add(1), 4096}, rw), std::invalid_argument);
    CHECK_THROWS_AS(memory.ReplaceAnonymous({base, 4095}, rw), std::invalid_argument);
    CHECK_THROWS_AS(memory.ReplaceAnonymous({base, 0}, rw), std::invalid_argument);
    CHECK_THROWS_AS(memory.ReplaceAnonymous(LowAddressGuard(), rw), std::invalid_argument);
    CHECK_THROWS_AS(memory.ReplaceAnonymous({base, 4096}, PageProtection::write), std::invalid_argument);
    CHECK_THROWS_AS(memory.ReplaceAnonymous({base, 4096}, static_cast<PageProtection>(0x80)), std::invalid_argument);
    CHECK_THROWS_AS(memory.ReplaceAnonymous({GuestAddress{0xfffff000}, 8192}, rw), std::overflow_error);
    CHECK(memory.Read32(base) == 0x12345678);
    CHECK(memory.TrySnapshot()->generation == before->generation);
    CHECK(memory.TrySnapshot()->pages_by_protection == before->pages_by_protection);

    const GuestAddress last{0xfffff000};
    memory.ReplaceAnonymous({last, 4096}, rw);
    memory.Write8(GuestAddress{0xffffffff}, 0x7f);
    memory.ReplaceAnonymous({last, 4096}, PageProtection::read);
    CHECK(memory.Read8(GuestAddress{0xffffffff}) == 0);
}

TEST_CASE("SBX-15 anonymous fixed replacement is atomic to checked readers") {
    using namespace ogplay::memory;
    AddressSpace memory;
    const GuestAddress base{0x10000};
    const auto rw = PageProtection::read | PageProtection::write;
    memory.Map({base, 8192}, rw);
    std::array<std::byte, 8192> marker;
    marker.fill(std::byte{0x5a});
    std::atomic<bool> started{false}, done{false}, intact{true};
    std::thread reader([&] {
        std::array<std::byte, 8192> output;
        started = true;
        do {
            try {
                memory.Read(base, output);
                if (!std::all_of(output.begin(), output.end(), [&](const auto byte) {
                        return byte == output.front();
                    }) || (output.front() != std::byte{} && output.front() != marker.front())) {
                    intact = false;
                }
            } catch (...) {
                intact = false;
            }
        } while (!done);
    });
    while (!started) std::this_thread::yield();
    for (int i = 0; i < 500; ++i) {
        memory.Write(base, marker);
        memory.ReplaceAnonymous({base, marker.size()}, rw);
    }
    done = true;
    reader.join();
    CHECK(intact);
}

TEST_CASE("guest atomic first fit skips guards reuses holes and preserves failure state") {
    using namespace ogplay::memory;
    AddressSpace memory;
    const GuestRange bounds{GuestAddress{0x10000}, 5 * 4096};
    const auto rw = PageProtection::read | PageProtection::write;
    memory.Map({GuestAddress{0x11000}, 4096}, PageProtection::none);
    CHECK(memory.MapAnywhere(bounds, 8192, rw).Value() == 0x12000);
    CHECK(memory.MapAnywhere(bounds, 4096, rw).Value() == 0x10000);
    CHECK_THROWS_AS(static_cast<void>(memory.MapAnywhere(bounds, 8192, rw)), std::bad_alloc);
    CHECK_THROWS_AS(static_cast<void>(memory.MapAnywhere(bounds, 0, rw)), std::invalid_argument);
    CHECK_THROWS_AS(static_cast<void>(memory.MapAnywhere(bounds, 1, rw)), std::invalid_argument);
    CHECK(memory.MapAnywhere(bounds, 4096, rw).Value() == 0x14000);
    memory.Write32(GuestAddress{0x12000}, 123);
    memory.Unmap({GuestAddress{0x12000}, 8192});
    CHECK(memory.MapAnywhere(bounds, 8192, rw).Value() == 0x12000);
    CHECK(memory.Read32(GuestAddress{0x12000}) == 0);
    CHECK_THROWS_AS(static_cast<void>(memory.Read8(GuestAddress{0x11000})), MemoryFault);
    CHECK(memory.MapAnywhere({GuestAddress{0xfffff000}, 4096}, 4096, rw).Value() == 0xfffff000);
    CHECK_THROWS_AS(static_cast<void>(memory.MapAnywhere(LowAddressGuard(), 4096, rw)),
                    std::bad_alloc);
}

TEST_CASE("guest atomic first fit serializes concurrent allocations") {
    using namespace ogplay::memory;
    AddressSpace memory;
    std::array<GuestAddress, 16> addresses;
    std::array<std::thread, 16> threads;
    for (std::size_t i = 0; i < threads.size(); ++i) {
        threads[i] = std::thread([&, i] {
            addresses[i] = memory.MapAnywhere({GuestAddress{0x10000}, 16 * 4096},
                                              4096, PageProtection::none);
        });
    }
    for (auto& thread : threads) thread.join();
    std::set<std::uint32_t> unique;
    for (const auto address : addresses) unique.insert(address.Value());
    CHECK(unique.size() == addresses.size());
}

TEST_CASE("guest address space reserves 4 GiB and enforces the low guard") {
    ogplay::memory::AddressSpace memory;
    CHECK(memory.ReservedSize() == ogplay::memory::kGuestAddressSpaceSize);
    CHECK(memory.PageSize() == 4096);
    CHECK_THROWS_AS(memory.Map(ogplay::memory::LowAddressGuard(),
                               ogplay::memory::PageProtection::read),
                    std::invalid_argument);
}

TEST_CASE("adjacent guest pages remain independent within host backing") {
    ogplay::memory::AddressSpace memory;
    const auto page = memory.PageSize();
    const ogplay::memory::GuestAddress first{0x10000};
    const auto second = first.Add(page);
    const ogplay::memory::GuestRange first_range{first, page};
    const ogplay::memory::GuestRange second_range{second, page};
    const auto writable = ogplay::memory::PageProtection::read |
                          ogplay::memory::PageProtection::write;

    memory.Map(first_range, writable);
    memory.Map(second_range, writable);
    const std::array first_marker{std::byte{0x11}};
    const std::array second_marker{std::byte{0x22}};
    memory.Write(first, first_marker);
    memory.Write(second, second_marker);
    memory.Protect(second_range, ogplay::memory::PageProtection::read |
                                     ogplay::memory::PageProtection::execute);

    memory.Unmap(first_range);
    std::array<std::byte, 1> output{};
    memory.Fetch(second, output);
    CHECK(output == second_marker);
    CHECK_THROWS_AS(memory.Write(second, first_marker),
                    ogplay::memory::MemoryFault);
    CHECK_THROWS_AS(memory.Read(first, output), ogplay::memory::MemoryFault);

    memory.Map(first_range, writable);
    memory.Read(first, output);
    CHECK(output == std::array<std::byte, 1>{});
    memory.Read(second, output);
    CHECK(output == second_marker);
}

TEST_CASE("anonymous remap clears reused and newly committed host pages without changing neighbors") {
    using namespace ogplay::memory;
    AddressSpace memory;
    const auto page = memory.PageSize();
    const auto size = 3 * memory.BackingPageSize();
    const GuestAddress base{0x10000};
    const auto rw = PageProtection::read | PageProtection::write;
    const GuestRange middle{base.Add(page), size - 2 * page};
    memory.Map({base, size}, rw);
    const std::vector marker(static_cast<std::size_t>(size), std::byte{0x5a});
    memory.Write(base, marker);
    memory.Protect({base, page}, PageProtection::none);
    memory.Protect({base.Add(size - page), page}, PageProtection::read | PageProtection::execute);

    memory.Unmap(middle);
    std::vector<std::byte> output(static_cast<std::size_t>(middle.Size()));
    CHECK_THROWS_AS(memory.ReadMapped(middle.Start(), output), MemoryFault);
    CHECK_THROWS_AS(static_cast<void>(memory.ResolveNativeRange(middle, AccessType::read)), MemoryFault);
    CHECK((*memory.DirectPageTable())[middle.Start().Value() >> kGuestPageBits] == nullptr);
    CHECK((*memory.DirectReadPageTable())[middle.Start().Value() >> kGuestPageBits] == nullptr);
    memory.Map(middle, rw);
    memory.Read(middle.Start(), output);
    CHECK(std::all_of(output.begin(), output.end(), [](const auto byte) { return byte == std::byte{}; }));
    for (const auto neighbor : {base, base.Add(size - page)}) {
        output.resize(static_cast<std::size_t>(page));
        memory.ReadMapped(neighbor, output);
        CHECK(std::all_of(output.begin(), output.end(), [](const auto byte) { return byte == std::byte{0x5a}; }));
        CHECK_THROWS_AS(memory.Write8(neighbor, 1), MemoryFault);
    }
}

TEST_CASE("anonymous discard clears full host pages and partial ends while preserving neighbors and direct tables") {
    using namespace ogplay::memory;
    AddressSpace memory;
    const auto page = memory.PageSize();
    std::uint64_t size = 0;
    SUBCASE("small discard uses byte clearing") {
        size = 3 * memory.BackingPageSize();
    }
    SUBCASE("large discard resets full host pages") {
        size = 128U * 1024U + 4 * memory.BackingPageSize();
    }
    const GuestAddress base{0x10000};
    const auto rw = PageProtection::read | PageProtection::write;
    memory.Map({base, size}, rw);
    const std::vector marker(static_cast<std::size_t>(size), std::byte{0x5a});
    memory.Write(base, marker);
    const GuestRange discard{base.Add(page), size - 2 * page};
    memory.Protect({base, page}, PageProtection::none);
    const auto direct_index = base.Add(memory.BackingPageSize()).Value() >> kGuestPageBits;
    auto* const direct = (*memory.DirectPageTable())[direct_index];
    auto* const direct_read = (*memory.DirectReadPageTable())[direct_index];
    REQUIRE(direct != nullptr);
    const auto generation = memory.TrySnapshot()->generation;
    const auto protections = memory.TrySnapshot()->pages_by_protection;

    memory.DiscardAnonymous(discard);
    CHECK(memory.TrySnapshot()->generation == generation);
    CHECK(memory.TrySnapshot()->pages_by_protection == protections);
    CHECK((*memory.DirectPageTable())[direct_index] == direct);
    CHECK((*memory.DirectReadPageTable())[direct_index] == direct_read);
    CHECK_THROWS_AS(static_cast<void>(memory.Read8(base)), MemoryFault);
    std::vector<std::byte> output(static_cast<std::size_t>(size));
    memory.ReadMapped(base, output);
    CHECK(std::equal(output.begin(), output.begin() + static_cast<std::ptrdiff_t>(page), marker.begin()));
    CHECK(std::all_of(output.begin() + static_cast<std::ptrdiff_t>(page),
                      output.end() - static_cast<std::ptrdiff_t>(page),
                      [](const auto byte) { return byte == std::byte{}; }));
    CHECK(std::equal(output.end() - static_cast<std::ptrdiff_t>(page), output.end(), marker.begin()));
    // A cached direct address remains usable after the host pages are replaced.
    CHECK(*direct == 0);
    *direct = 0x7b;
    CHECK(memory.Read8(base.Add(memory.BackingPageSize())) == 0x7b);
}

TEST_CASE("guest mappings support copy protect fault and zeroed remap") {
    ogplay::memory::AddressSpace memory;
    const auto page = memory.PageSize();
    const ogplay::memory::GuestAddress start{0x10000};
    const ogplay::memory::GuestRange range{start, page};
    memory.Map(range, ogplay::memory::PageProtection::read |
                          ogplay::memory::PageProtection::write);

    const std::array input{std::byte{0x12}, std::byte{0x34}, std::byte{0x56}};
    memory.Write(start.Add(7), input, 41);
    std::array<std::byte, input.size()> output{};
    memory.Read(start.Add(7), output, 41);
    CHECK(output == input);
    CHECK_THROWS_AS(memory.Map(range, ogplay::memory::PageProtection::read),
                    std::logic_error);

    memory.Protect(range, ogplay::memory::PageProtection::read);
    try {
        memory.Write(start, input, 77);
        FAIL("write to read-only guest memory did not fault");
    } catch (const ogplay::memory::MemoryFault& fault) {
        CHECK(fault.Address() == start);
        CHECK(fault.Access() == ogplay::memory::AccessType::write);
        CHECK(fault.Reason() == ogplay::memory::FaultReason::permission_denied);
        CHECK(fault.ThreadId() == 77);
    }

    memory.Protect(range, ogplay::memory::PageProtection::none);
    CHECK_NOTHROW(memory.ValidateMapped(range, 78));
    try {
        memory.Read(start, output, 78);
        FAIL("read from PROT_NONE guest memory did not fault");
    } catch (const ogplay::memory::MemoryFault& fault) {
        CHECK(fault.Reason() ==
              ogplay::memory::FaultReason::permission_denied);
        CHECK(fault.ThreadId() == 78);
    }
    CHECK_THROWS_AS(memory.Map(range, ogplay::memory::PageProtection::read),
                    std::logic_error);
    const auto protected_snapshot = memory.CaptureSnapshot();
    memory.Protect(range, ogplay::memory::PageProtection::read);
    memory.RestoreSnapshot(protected_snapshot);
    CHECK_THROWS_AS(memory.Read(start, output),
                    ogplay::memory::MemoryFault);
    memory.Protect(range, ogplay::memory::PageProtection::read);

    memory.Unmap(range);
    CHECK_THROWS_AS(memory.ValidateMapped(range),
                    ogplay::memory::MemoryFault);
    CHECK_THROWS_AS(memory.Read(start, output), ogplay::memory::MemoryFault);
    memory.Map(range, ogplay::memory::PageProtection::read |
                          ogplay::memory::PageProtection::write);
    memory.Read(start.Add(7), output);
    CHECK(output == std::array<std::byte, input.size()>{});
}

TEST_CASE("guest mapping validates alignment permissions and the final page") {
    ogplay::memory::AddressSpace memory;
    const auto page = memory.PageSize();
    CHECK_THROWS_AS(
        memory.Map(ogplay::memory::GuestRange(ogplay::memory::GuestAddress{0x10001}, page),
                   ogplay::memory::PageProtection::read),
        std::invalid_argument);
    CHECK_THROWS_AS(
        memory.Map(ogplay::memory::GuestRange(ogplay::memory::GuestAddress{0x10000}, page),
                   ogplay::memory::PageProtection::write),
        std::invalid_argument);

    const auto final_value = ogplay::memory::kGuestAddressSpaceSize - page;
    const ogplay::memory::GuestAddress final_address{
        static_cast<std::uint32_t>(final_value)};
    const ogplay::memory::GuestRange final_page{final_address, page};
    memory.Map(final_page, ogplay::memory::PageProtection::read |
                             ogplay::memory::PageProtection::write);
    const std::array marker{std::byte{0x7f}};
    memory.Write(ogplay::memory::GuestAddress{0xffffffff}, marker);
    std::array<std::byte, 1> output{};
    memory.Read(ogplay::memory::GuestAddress{0xffffffff}, output);
    CHECK(output == marker);
}

TEST_CASE("guest C string scan is page aware bounded and fault precise") {
    ogplay::memory::AddressSpace memory;
    const auto page = memory.PageSize();
    const ogplay::memory::GuestAddress first{0x30000U};
    const auto second = first.Add(page);
    const auto writable = ogplay::memory::PageProtection::read |
                          ogplay::memory::PageProtection::write;
    memory.Map({first, page}, writable);
    memory.Map({second, page}, writable);

    const auto crossing = first.Add(page - 2U);
    const std::array text{
        std::byte{'a'}, std::byte{'b'}, std::byte{'c'}, std::byte{}};
    memory.Write(crossing, text, 91);
    CHECK(memory.CStringLength(crossing, text.size(), 91) == 3U);
    memory.Write8(first.Add(17U), 0U, 91);
    CHECK(memory.CStringLength(first.Add(17U), 1U, 91) == 0U);

    CHECK(memory.BoundedCStringLength(crossing, 1U) == 1U);
    CHECK(memory.BoundedCStringLength(crossing, 3U) == 3U);
    CHECK(memory.BoundedCStringLength(crossing, 4U) == 3U);
    memory.Protect({second, page}, ogplay::memory::PageProtection::none);
    CHECK(memory.BoundedCStringLength(second, 0U) == 0U);
    CHECK(memory.BoundedCStringLength(crossing, 2U) == 2U);
    CHECK_THROWS_AS(static_cast<void>(memory.BoundedCStringLength(crossing, 3U)), ogplay::memory::MemoryFault);
    CHECK_THROWS_AS(static_cast<void>(
                        memory.CStringLength(crossing, 2U, 92)),
                    std::length_error);
    try {
        static_cast<void>(memory.CStringLength(crossing, 4U, 93));
        FAIL("cross-page C string scan did not fault");
    } catch (const ogplay::memory::MemoryFault& fault) {
        CHECK(fault.Address() == second);
        CHECK(fault.Access() == ogplay::memory::AccessType::read);
        CHECK(fault.Reason() ==
              ogplay::memory::FaultReason::permission_denied);
        CHECK(fault.ThreadId() == 93U);
    }
    memory.Write8(crossing.Add(1U), 0U);
    CHECK(memory.BoundedCStringLength(crossing, 4U) == 1U);
    CHECK_THROWS_AS(static_cast<void>(memory.CStringLength(first, 0U, 94)),
                    std::length_error);
}

TEST_CASE("VFS-05 mapping metadata tracks permissions replacement and holes") {
    using namespace ogplay::memory;
    AddressSpace space;
    space.Map({GuestAddress{0x10000}, 0x3000}, PageProtection::read | PageProtection::write);
    space.Protect({GuestAddress{0x11000}, 0x1000}, PageProtection::none);
    auto maps = space.DescribeMappings();
    REQUIRE(maps.size() == 3);
    CHECK(maps[1].range.Start().Value() == 0x11000);
    CHECK(maps[1].protection == PageProtection::none);
    CHECK_THROWS_AS(static_cast<void>(space.DescribeMappings(2)), std::length_error);
    space.Unmap({GuestAddress{0x11000}, 0x1000});
    CHECK(space.DescribeMappings().size() == 2);
    space.ReplaceAnonymous({GuestAddress{0x11000}, 0x1000}, PageProtection::read | PageProtection::write);
    maps = space.DescribeMappings();
    REQUIRE(maps.size() == 1);
    CHECK(maps[0].range.Size() == 0x3000);
    space.Map({GuestAddress{0xfffff000}, 0x1000}, PageProtection::execute);
    maps = space.DescribeMappings();
    CHECK(static_cast<std::uint64_t>(maps.back().range.Start().Value()) + maps.back().range.Size() == (UINT64_C(1) << 32U));
    maps = space.DescribeMappings({GuestAddress{0xfffff000}, 0x1000});
    REQUIRE(maps.size() == 1);
    CHECK(maps.front().range.EndExclusive() == kGuestAddressSpaceSize);

    space.Map({GuestAddress{0x14000}, 0x3000}, PageProtection::none);
    const GuestRange query{GuestAddress{0x11000}, 0x5000};
    maps = space.DescribeMappings(query, 2);
    REQUIRE(maps.size() == 2);
    CHECK(maps[0].range == GuestRange(GuestAddress{0x11000}, 0x2000));
    CHECK(maps[0].protection == (PageProtection::read | PageProtection::write));
    CHECK(maps[1].range == GuestRange(GuestAddress{0x14000}, 0x2000));
    CHECK(maps[1].protection == PageProtection::none);
    CHECK(space.DescribeMappings({GuestAddress{0x13000}, 0x1000}).empty());
    CHECK_THROWS_AS(static_cast<void>(space.DescribeMappings(query, 1)), std::length_error);
    CHECK_THROWS_AS(static_cast<void>(space.DescribeMappings({GuestAddress{0x11001}, 0x1000})), std::invalid_argument);
    CHECK_THROWS_AS(static_cast<void>(space.DescribeMappings({GuestAddress{0x11000}, 0x1001})), std::invalid_argument);

    AddressSpace other;
    CHECK(other.DescribeMappings().empty());
}

TEST_CASE("mapping subscriptions publish committed ranges and retire safely") {
    using namespace ogplay::memory;
    AddressSpace space;
    std::vector<GuestRange> changed;
    auto subscription = space.ObserveMappingChanges([&](GuestRange range) {
        static_cast<void>(space.DescribeMappings()); // No ledger lock held.
        changed.push_back(range);
    });
    const GuestAddress page{0x10000};
    const auto rw = PageProtection::read | PageProtection::write;
    space.Map({page, 4096}, rw);
    space.Write32(page, 1); // Ordinary writes still require guest cacheflush.
    CHECK(changed.size() == 1);
    CHECK_THROWS(space.Map({page, 4096}, rw));
    CHECK_THROWS(space.Protect({page.Add(4096), 4096}, PageProtection::none));
    CHECK(changed.size() == 1);
    space.Protect({page, 4096}, PageProtection::none);
    space.ReplaceAnonymous({page, 4096}, rw);
    const auto allocated = space.MapAnywhere({page, 8192}, 4096, rw);
    CHECK(allocated == page.Add(4096));
    const auto snapshot = space.CaptureSnapshot();
    space.Unmap({page, 4096});
    space.RestoreSnapshot(snapshot);
    REQUIRE(changed.size() == 6);
    CHECK(changed[0].Start() == page);
    CHECK(changed[3].Start() == allocated);
    CHECK(changed[5].Start() == GuestAddress{0});
    CHECK(changed[5].Size() == kGuestAddressSpaceSize);
    subscription.reset();
    space.Unmap({page, 8192});
    CHECK(changed.size() == 6);
    // Unsubscribing after the address space is gone is also safe.
    MappingChangeSubscription expired;
    { AddressSpace temporary; expired = temporary.ObserveMappingChanges([](GuestRange) {}); }
    expired.reset();
}

TEST_CASE("Java payload protected ownership preserves adjacent 4 KiB pages on host backing") {
    using namespace ogplay::memory;
    AddressSpace space, foreign;
    std::vector<std::string> denied;
    auto owner = space.RegisterProtectedOwner([&](std::string_view operation) { denied.emplace_back(operation); });
    const GuestRange bounds{GuestAddress{0x10000}, 0x100000};
    const auto start = space.MapProtectedAnywhere(owner, bounds, 4096);
    const GuestRange protected_page{start, 4096};
    const GuestRange neighbor{start.Add(4096), 4096};
    space.Map(neighbor, PageProtection::read | PageProtection::write);
    space.Write32(neighbor.Start(), 0xaabbccdd);
    CHECK_THROWS_AS(space.Protect({start, 8192}, PageProtection::read), ProtectedMappingError);
    CHECK_THROWS_AS(space.Unmap({start, 8192}), ProtectedMappingError);
    CHECK_THROWS_AS(space.ReplaceAnonymous({start, 8192}, PageProtection::none), ProtectedMappingError);
    CHECK(space.Read32(neighbor.Start()) == 0xaabbccdd);
    CHECK_THROWS_AS(static_cast<void>(space.ResolveProtected(owner, {start.Add(4092), 8})), std::invalid_argument);
    CHECK_THROWS_AS(static_cast<void>(foreign.ResolveProtected(owner, protected_page)), std::invalid_argument);
    CHECK_THROWS_AS(space.UnmapProtected(owner, {start, 8192}), std::invalid_argument);
    space.UnmapProtected(owner, protected_page);
    CHECK(space.Read32(neighbor.Start()) == 0xaabbccdd);
    CHECK(space.DirectPageTable()->at(start.Value() >> kGuestPageBits) == nullptr);
    CHECK(space.DirectPageTable()->at(neighbor.Start().Value() >> kGuestPageBits) != nullptr);
    CHECK(denied.size() == 3);
}

TEST_CASE("guest reserved windows exclude broad first fit without mapping or snapshot state") {
    using namespace ogplay::memory;
    AddressSpace space;
    const auto rw = PageProtection::read | PageProtection::write;
    const GuestRange first{GuestAddress{0x14000}, 0x4000};
    const GuestRange second{GuestAddress{0x20000}, 0x4000};
    const auto before = space.TrySnapshot();
    REQUIRE(before.has_value());
    space.ReserveWindow(second);
    space.ReserveWindow(first);
    CHECK(space.ReservedWindows() == std::vector<GuestRange>{first, second});
    CHECK(space.TrySnapshot()->pages_by_protection == before->pages_by_protection);
    CHECK(space.TrySnapshot()->generation == before->generation);
    CHECK(space.DescribeMappings(16).empty());
    const auto empty = space.CaptureSnapshot();
    CHECK(empty.mappings.empty());
    CHECK_THROWS_AS(space.ReserveWindow(first), std::invalid_argument);
    CHECK_THROWS_AS(space.ReserveWindow({GuestAddress{0x30001}, 4096}), std::invalid_argument);
    // Neither window is mapped. A large allocation cannot straddle either one.
    CHECK(space.MapAnywhere({GuestAddress{0x10000}, 0x30000}, 0x9000, rw).Value() == 0x24000);
    CHECK(space.MapAnywhere({GuestAddress{0x13000}, 0x8000}, 8192, rw).Value() == 0x18000);
    const GuestRange interior{GuestAddress{0x15000}, 8192};
    CHECK(space.MapAnywhere(interior, 4096, rw).Value() == 0x15000);
    space.Map({first.Start(), 4096}, rw);
    CHECK_THROWS_AS(space.Map({first.Start(), 4096}, rw), std::logic_error);
    space.Write32(first.Start(), 123);
    space.Protect({first.Start(), 4096}, PageProtection::read);
    CHECK(space.Read32(first.Start()) == 123);
    space.RestoreSnapshot(empty);
    CHECK(space.DescribeMappings(16).empty());
    CHECK(space.OverlapsReservedWindow(first));
    CHECK(space.MapAnywhere({first.Start(), 0xc000}, 4096, rw).Value() == 0x18000);
    space.Map({first.Start(), 4096}, rw);
    space.Unmap({first.Start(), 4096});
    CHECK(space.MapAnywhere(first, 4096, rw) == first.Start());
}

TEST_CASE("guest first fit crosses adjacent and partially overlapped reserved windows") {
    using namespace ogplay::memory;
    AddressSpace space;
    space.ReserveWindow({GuestAddress{0x30000}, 0x2000});
    space.ReserveWindow({GuestAddress{0x10000}, 0x4000});
    space.ReserveWindow({GuestAddress{0x14000}, 0x2000});
    const auto none = PageProtection::none;
    // Bounds start inside the first window and end inside the last one.
    const GuestRange bounds{GuestAddress{0x12000}, 0x1f000};
    CHECK(space.MapAnywhere(bounds, 4096, none).Value() == 0x16000);
    CHECK(space.MapAnywhere(bounds, 0x19000, none).Value() == 0x17000);
    CHECK_THROWS_AS(static_cast<void>(space.MapAnywhere(bounds, 4096, none)), std::bad_alloc);
    // Adjacent windows stay separate: bounds spanning both contain neither.
    CHECK_THROWS_AS(static_cast<void>(space.MapAnywhere({GuestAddress{0x10000}, 0x6000}, 4096, none)), std::bad_alloc);
    CHECK(space.MapAnywhere({GuestAddress{0x14000}, 0x2000}, 4096, none).Value() == 0x14000);
}

TEST_CASE("guest highest placement abuts existing mappings and skips reserved windows") {
    using namespace ogplay::memory;
    AddressSpace space;
    space.ReserveWindow({GuestAddress{0x14000}, 0x2000});
    space.ReserveWindow({GuestAddress{0x1c000}, 0x4000});
    const auto none = PageProtection::none;
    const auto highest = [&](const GuestRange& bounds, const std::uint64_t size) {
        return space.MapAnywhere(bounds, size, none, {}, MapPlacement::highest).Value();
    };
    // Bounds start inside the low guard and end inside the last window.
    const GuestRange bounds{GuestAddress{0xe000}, 0x10000};
    CHECK(highest(bounds, 0x2000) == 0x1a000);
    CHECK(highest(bounds, 0x1000) == 0x19000);
    CHECK(highest(bounds, 0x4000) == 0x10000);
    space.Unmap({GuestAddress{0x1a000}, 0x2000});
    CHECK(highest(bounds, 0x1000) == 0x1b000);
    CHECK(highest(bounds, 0x3000) == 0x16000);
    CHECK_THROWS_AS(static_cast<void>(highest(bounds, 0x2000)), std::bad_alloc);
    CHECK(highest(bounds, 0x1000) == 0x1a000);
    CHECK_THROWS_AS(static_cast<void>(highest(bounds, 0x1000)), std::bad_alloc);
    CHECK_THROWS_AS(static_cast<void>(highest(bounds, 1)), std::invalid_argument);
    // Bounds contained by one window may allocate within it.
    CHECK(highest({GuestAddress{0x14000}, 0x2000}, 0x1000) == 0x15000);
    CHECK(highest({GuestAddress{0xfffff000}, 4096}, 4096) == 0xfffff000);
}

TEST_CASE("guest placement matches a page by page search across fully mapped blocks") {
    using namespace ogplay::memory;
    constexpr std::uint32_t kPage = 4096;
    constexpr std::uint32_t kFirst = 0x10000 / kPage;
    constexpr std::uint32_t kLast = kFirst + 1500;
    constexpr std::array windows{std::pair{300U, 420U}, std::pair{1000U, 1040U}};
    AddressSpace space;
    for (const auto& [begin, end] : windows)
        space.ReserveWindow({GuestAddress{begin * kPage}, std::uint64_t{end - begin} * kPage});
    std::vector<bool> mapped(kLast, false);
    const auto usable = [&](const std::uint32_t page) {
        return !mapped[page] && std::ranges::none_of(windows, [&](const auto& window) {
            return page >= window.first && page < window.second;
        });
    };
    const auto expected = [&](const std::uint32_t first, const std::uint32_t last, const std::uint32_t count,
                              const bool highest) {
        std::uint32_t found{};
        for (std::uint32_t page = first; page + count <= last; ++page) {
            bool fits = true;
            for (std::uint32_t i = 0; fits && i < count; ++i)
                fits = usable(page + i);
            if (!fits) continue;
            found = page * kPage;
            if (!highest) break;
        }
        return found;
    };
    std::uint32_t seed = 1;
    const auto next = [&](const std::uint32_t limit) {
        seed = seed * 1664525U + 1013904223U;
        return (seed >> 8U) % limit;
    };
    int placed{};
    for (int step = 0; step < 3000; ++step) {
        if (step % 1000 == 999) space.RestoreSnapshot(space.CaptureSnapshot());
        if (next(3) == 0) {
            const auto page = kFirst + next(kLast - kFirst);
            auto end = page;
            const auto limit = std::min(kLast, page + 1 + next(300));
            while (end < limit && mapped[end])
                mapped[end++] = false;
            if (end != page) space.Unmap({GuestAddress{page * kPage}, std::uint64_t{end - page} * kPage});
            continue;
        }
        const auto first = kFirst + next(200);
        const auto last = kLast - next(200);
        const auto count = 1 + next(next(4) == 0 ? 300 : 8);
        const auto placement = next(2) == 0 ? MapPlacement::highest : MapPlacement::lowest;
        const auto want = expected(first, last, count, placement == MapPlacement::highest);
        std::uint32_t got{};
        try {
            got = space
                      .MapAnywhere({GuestAddress{first * kPage}, std::uint64_t{last - first} * kPage},
                                   std::uint64_t{count} * kPage, PageProtection::none, {}, placement)
                      .Value();
        } catch (const std::bad_alloc&) {
        }
        REQUIRE(got == want);
        if (got == 0) continue;
        ++placed;
        std::fill_n(mapped.begin() + got / kPage, count, true);
    }
    CHECK(placed > 500);
}

TEST_CASE("protected payload placement honors reserved windows and contained bounds") {
    using namespace ogplay::memory;
    AddressSpace space;
    const GuestRange window{GuestAddress{0x20000}, 0x10000};
    space.ReserveWindow(window);
    auto owner = space.RegisterProtectedOwner([](std::string_view) {});
    const GuestRange bounds{GuestAddress{0x10000}, 0x40000};
    const auto first = space.MapProtectedAnywhere(owner, bounds, 0x10000);
    const auto second = space.MapProtectedAnywhere(owner, bounds, 0x10000);
    CHECK(first.Value() == 0x10000);
    CHECK(second.Value() == 0x30000);
    const auto inside = space.MapProtectedAnywhere(owner, window, 4096);
    CHECK(inside == window.Start());
    space.UnmapProtected(owner, {first, 0x10000});
    space.UnmapProtected(owner, {second, 0x10000});
    space.UnmapProtected(owner, {inside, 4096});
}

TEST_CASE("concurrent first fit skips every unmapped page of a reserved window") {
    using namespace ogplay::memory;
    AddressSpace space;
    space.ReserveWindow({GuestAddress{0x10000}, 16 * 4096});
    std::array<GuestAddress, 16> addresses;
    std::array<std::thread, 16> threads;
    for (std::size_t i = 0; i < threads.size(); ++i) {
        threads[i] = std::thread([&, i] {
            addresses[i] = space.MapAnywhere({GuestAddress{0x10000}, 32 * 4096}, 4096, PageProtection::none);
        });
    }
    for (auto& thread : threads)
        thread.join();
    CHECK(std::set<GuestAddress>(addresses.begin(), addresses.end()).size() == addresses.size());
    for (const auto address : addresses)
        CHECK(address.Value() >= 0x20000);
}

TEST_CASE("anonymous relocation copies protected bytes publishes tables and notifies both ranges") {
    using namespace ogplay::memory;
    AddressSpace space;
    const auto rw = PageProtection::read | PageProtection::write;
    const auto rx = PageProtection::read | PageProtection::execute;
    const GuestAddress source{0x11000}, target{0x21000};
    space.Map({source, 3 * 4096}, rw);
    space.Write32(source, 0x12345678);
    space.Write32(source.Add(4096), 0x87654321);
    space.Write32(source.Add(8192), 0xabcdef01);
    space.Protect({source, 4096}, PageProtection::none);
    space.Protect({source.Add(4096), 4096}, rx);
    space.Map({target.Subtract(4096), 6 * 4096}, rw);
    space.Write32(target.Subtract(4096), 77);
    space.Write32(target.Add(4 * 4096), 88);
    const auto generation = space.TrySnapshot()->generation;
    std::vector<GuestRange> changed;
    auto observer = space.ObserveMappingChanges([&](GuestRange range) {
        CHECK(space.TrySnapshot()->generation == generation + 1);  // Ledger lock is released.
        changed.push_back(range);
    });
    CHECK(space.RelocateAnonymous({source, 3 * 4096}, {target, 4 * 4096}, 4 * 4096, PageProtection::read) == target);
    REQUIRE(changed.size() == 2);
    CHECK(changed[0] == GuestRange{source, 3 * 4096});
    CHECK(changed[1] == GuestRange{target, 4 * 4096});
    CHECK_THROWS_AS(space.ValidateMapped({source, 4096}), MemoryFault);
    CHECK_THROWS_AS(space.Read32(target), MemoryFault);
    std::array<std::byte, 4> bytes{};
    space.ReadMapped(target, bytes);
    CHECK(bytes == std::array{std::byte{0x78}, std::byte{0x56}, std::byte{0x34}, std::byte{0x12}});
    CHECK(space.Read32(target.Add(4096)) == 0x87654321);
    CHECK(space.Read32(target.Add(8192)) == 0xabcdef01);
    CHECK_NOTHROW(space.Fetch(target.Add(4096), bytes));
    CHECK_THROWS_AS(space.Write32(target.Add(4096), 0), MemoryFault);
    CHECK_THROWS_AS(space.Write32(target.Add(3 * 4096), 0), MemoryFault);
    std::array<std::byte, 4096> zeros{};
    space.Read(target.Add(3 * 4096), zeros);
    CHECK(zeros == std::array<std::byte, 4096>{});
    for (unsigned i = 0; i < 3; ++i) {
        CHECK((*space.DirectPageTable())[(source.Value() >> 12) + i] == nullptr);
        CHECK((*space.DirectReadPageTable())[(source.Value() >> 12) + i] == nullptr);
    }
    const auto index = target.Value() >> 12;
    CHECK((*space.DirectPageTable())[index] == nullptr);
    CHECK((*space.DirectPageTable())[index + 1] == nullptr);
    CHECK((*space.DirectPageTable())[index + 2] != nullptr);
    CHECK((*space.DirectPageTable())[index + 3] == nullptr);
    CHECK((*space.DirectReadPageTable())[index] == nullptr);
    for (unsigned i = 1; i < 4; ++i)
        CHECK((*space.DirectReadPageTable())[index + i] != nullptr);
    CHECK(space.Read32(target.Subtract(4096)) == 77);
    CHECK(space.Read32(target.Add(4 * 4096)) == 88);
}

TEST_CASE("anonymous relocation selects free space or truncates without touching host page neighbors") {
    using namespace ogplay::memory;
    for (const auto placement : {MapPlacement::lowest, MapPlacement::highest}) {
        AddressSpace space;
        const auto rw = PageProtection::read | PageProtection::write;
        const GuestAddress source{0x10000};
        space.Map({source, 3 * 4096}, rw);
        space.Write32(source, 42);
        space.Write32(source.Add(8192), 99);
        space.ReserveWindow({GuestAddress{0x20000}, 8192});
        const auto target =
            space.RelocateAnonymous({source, 8192}, {GuestAddress{0x20000}, 5 * 4096}, 4096, rw, placement);
        CHECK(target.Value() == (placement == MapPlacement::lowest ? 0x22000U : 0x24000U));
        CHECK(space.Read32(target) == 42);
        CHECK(space.Read32(source.Add(8192)) == 99);
        CHECK_THROWS_AS(space.ValidateMapped({source, 8192}), MemoryFault);
    }
}

TEST_CASE("anonymous relocation rejects invalid source protected owners and unavailable destinations atomically") {
    using namespace ogplay::memory;
    AddressSpace space;
    const auto rw = PageProtection::read | PageProtection::write;
    const GuestAddress source{0x10000}, target{0x20000};
    space.Map({source, 4096}, rw);
    space.Map({target, 4096}, rw);
    space.Write32(source, 11);
    space.Write32(target, 22);
    std::vector<std::string> diagnostics;
    auto owner = space.RegisterProtectedOwner([&](std::string_view operation) { diagnostics.emplace_back(operation); });
    const auto protected_page = space.MapProtectedAnywhere(owner, {GuestAddress{0x30000}, 0x10000}, 4096);
    space.Write32(protected_page, 33);
    const auto before = space.TrySnapshot();
    std::size_t notifications{};
    auto observer = space.ObserveMappingChanges([&](GuestRange) { ++notifications; });
    CHECK_THROWS_AS(space.RelocateAnonymous({source, 8192}, {target, 4096}, 4096, rw), MemoryFault);
    CHECK_THROWS_AS(space.RelocateAnonymous({source, 4096}, {target, 4096}, 4096, rw, MapPlacement::lowest),
                    std::bad_alloc);
    CHECK_THROWS_AS(space.RelocateAnonymous({source, 4096}, {source, 8192}, 8192, rw), std::invalid_argument);
    CHECK_THROWS_AS(space.RelocateAnonymous({protected_page, 4096}, {target, 4096}, 4096, rw), ProtectedMappingError);
    CHECK_THROWS_AS(space.RelocateAnonymous({source, 4096}, {protected_page, 4096}, 4096, rw), ProtectedMappingError);
    CHECK(space.TrySnapshot()->generation == before->generation);
    CHECK(space.TrySnapshot()->pages_by_protection == before->pages_by_protection);
    CHECK(space.Read32(source) == 11);
    CHECK(space.Read32(target) == 22);
    CHECK(space.Read32(protected_page) == 33);
    CHECK((*space.DirectPageTable())[source.Value() >> 12] != nullptr);
    CHECK((*space.DirectReadPageTable())[target.Value() >> 12] != nullptr);
    CHECK(notifications == 0);
    CHECK(diagnostics == std::vector<std::string>{"mremap", "mremap"});
}

TEST_CASE("internal mapped writes bypass guest protection and publish generation changes") {
    using namespace ogplay::memory;
    AddressSpace memory;
    const GuestAddress base{0x61000000};
    memory.Map({base, 4096}, PageProtection::none);
    std::size_t changes{};
    auto subscription = memory.ObserveMappingChanges([&](const GuestRange& range) {
        CHECK(range.Start() == base);
        ++changes;
    });
    const auto ticket_generation = memory.TrySnapshot()->generation;
    const std::array bytes{std::byte{0x51}, std::byte{0x62}};
    memory.WriteMapped(base, bytes);
    CHECK(changes == 1);
    CHECK(memory.TrySnapshot()->generation > ticket_generation);
    CHECK_THROWS_AS((void)memory.Read8(base), MemoryFault);
    std::array<std::byte, 2> stored{};
    memory.ReadMapped(base, stored);
    CHECK(stored == bytes);
    CHECK_THROWS_AS(memory.WriteMapped(base.Add(4095), bytes), MemoryFault);
    CHECK(changes == 1);
    std::array<std::byte, 1> tail{};
    memory.ReadMapped(base.Add(4095), tail);
    CHECK(tail[0] == std::byte{});
}

TEST_CASE("AddressSpace AccessiblePrefix stops at holes permissions and the A32 boundary") {
    using namespace ogplay::memory;
    AddressSpace memory;
    const GuestAddress base(0x30000);
    memory.Map({base, 4096}, PageProtection::read | PageProtection::write);
    memory.Map({base.Add(4096), 4096}, PageProtection::read);
    const auto start = base.Add(4093);
    CHECK(memory.AccessiblePrefix(start, 0, AccessType::read) == 0);
    CHECK(memory.AccessiblePrefix(start, 10, AccessType::read) == 10);
    CHECK(memory.AccessiblePrefix(start, 8192, AccessType::read) == 4099);
    CHECK(memory.AccessiblePrefix(start, 8192, AccessType::write) == 3);
    CHECK(memory.AccessiblePrefix(start, 5, AccessType::execute) == 0);
    CHECK(memory.AccessiblePrefix(base.Add(8192), 1, AccessType::read) == 0);
    memory.Map({GuestAddress(0xfffff000), 4096}, PageProtection::read);
    CHECK(memory.AccessiblePrefix(GuestAddress(0xfffffffa), UINT64_MAX, AccessType::read) == 6);
}
