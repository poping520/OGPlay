#pragma once

#include <atomic>
#include <cstdint>
#include <type_traits>

namespace fastarm {

// A naturally aligned transfer in a direct page is one memory access, including
// when a trace hands its last instructions to the reference interpreter.
template <typename T>
std::atomic_ref<T> DirectAtomic(std::uintptr_t host) noexcept {
    static_assert(std::atomic_ref<T>::is_always_lock_free && std::atomic_ref<T>::required_alignment <= sizeof(T));
    return std::atomic_ref<T>(*reinterpret_cast<T*>(host));
}

template <typename T>
T LoadAligned(std::uintptr_t host) noexcept {
    // Sign extension happens after the same unsigned load used by LDREX.
    return static_cast<T>(DirectAtomic<std::make_unsigned_t<T>>(host).load(std::memory_order_relaxed));
}

template <typename T>
void StoreAligned(std::uintptr_t host, T value) noexcept {
    DirectAtomic<T>(host).store(value, std::memory_order_relaxed);
}

}  // namespace fastarm
