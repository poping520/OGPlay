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

bool AddressSpace::FetchWord(std::uint32_t address, std::uint32_t& word) const noexcept {
    const std::size_t page = address >> kPageBits;
    if ((address & 3) != 0 || executable_[page] == 0) return false;
    std::memcpy(&word, reinterpret_cast<const void*>(read_[page] + address), sizeof(word));
    return true;
}

}  // namespace fastarm
