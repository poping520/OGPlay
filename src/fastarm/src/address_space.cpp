#include "fastarm/address_space.h"

#include <cstdlib>
#include <cstring>
#include <new>

namespace fastarm {
namespace {

// calloc leaves untouched table pages uncommitted on every supported host.
template <typename T>
T* AllocateTable() {
    auto* table = static_cast<T*>(std::calloc(AddressSpace::kPageCount, sizeof(T)));
    if (table == nullptr) throw std::bad_alloc();
    return table;
}

}  // namespace

void AddressSpace::Free::operator()(void* pointer) const noexcept {
    std::free(pointer);
}

AddressSpace::AddressSpace()
    : read_(AllocateTable<std::uintptr_t>()), write_(AllocateTable<std::uintptr_t>()),
      executable_(AllocateTable<std::uint8_t>()) {}

bool AddressSpace::Map(GuestAddress guest, void* host, std::size_t size, Permission permission) {
    if (host == nullptr) return false;
    return Update(guest, static_cast<std::uint8_t*>(host), size, permission);
}

bool AddressSpace::Unmap(GuestAddress guest, std::size_t size) {
    return Update(guest, nullptr, size, Permission::None);
}

bool AddressSpace::Update(GuestAddress guest, std::uint8_t* host, std::size_t size, Permission permission) {
    const std::uint64_t start = Value(guest);
    const auto host_bits = reinterpret_cast<std::uintptr_t>(host);
    if (((start | size | host_bits) & (kPageSize - 1)) != 0) return false;
    if (start + size > (std::uint64_t{1} << 32)) return false;
    // A zero bias means "not mapped", so an identity mapping cannot be represented.
    if (host != nullptr && host_bits == start) return false;
    for (std::uint64_t offset = 0; offset < size; offset += kPageSize) {
        const std::size_t page = static_cast<std::size_t>((start + offset) >> kPageBits);
        const std::uintptr_t bias = host_bits - static_cast<std::uintptr_t>(start);
        read_[page] = Has(permission, Permission::Read) ? bias : 0;
        write_[page] = Has(permission, Permission::Write) ? bias : 0;
        executable_[page] = Has(permission, Permission::Execute) && Has(permission, Permission::Read) ? 1 : 0;
    }
    ++generation_;
    return true;
}

void AddressSpace::SetDataPage(GuestAddress guest, const void* read, void* write) noexcept {
    const auto page = Value(guest) >> kPageBits;
    const auto base = page << kPageBits;
    read_[page] = read ? reinterpret_cast<std::uintptr_t>(read) - base : 0;
    write_[page] = write ? reinterpret_cast<std::uintptr_t>(write) - base : 0;
    executable_[page] = 0;
}

bool AddressSpace::Fetch(std::uint32_t pc, std::uint32_t& instruction) const noexcept {
    const auto half = [this](std::uint32_t address, std::uint16_t& value) {
        const std::size_t page = address >> kPageBits;
        if (executable_[page] == 0) return false;
        std::memcpy(&value, reinterpret_cast<const void*>(read_[page] + address), sizeof(value));
        return true;
    };
    std::uint16_t first = 0;
    std::uint16_t second = 0;
    if ((pc & 1) == 0) {
        if ((pc & 2) != 0 || !half(pc, first) || !half(pc + 2, second)) return false;
        instruction = first | std::uint32_t{second} << 16;
        return true;
    }
    const std::uint32_t address = pc - 1;
    if (!half(address, first)) return false;
    instruction = first;
    if (first < 0xE800) return true;
    if (!half(address + 2, second)) return false;
    instruction = std::uint32_t{first} << 16 | second;
    return true;
}

}  // namespace fastarm
