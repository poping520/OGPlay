#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace fastarm {

// Shared by the standalone tests and benchmark. Also covers 16 KiB host pages.
inline constexpr std::align_val_t kPageAlignment{0x4000};

struct PageDeleter {
    void operator()(std::uint8_t* data) const noexcept { ::operator delete(data, kPageAlignment); }
};

using PageBuffer = std::unique_ptr<std::uint8_t, PageDeleter>;

inline PageBuffer AllocatePages(std::size_t size) {
    PageBuffer pages(static_cast<std::uint8_t*>(::operator new(size, kPageAlignment)));
    std::memset(pages.get(), 0, size);
    return pages;
}

}  // namespace fastarm
