#pragma once

#include "fastarm/address_space.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

#ifdef _WIN32
#include <vector>
#else
#include <sys/mman.h>
#endif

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

// Each fixture owns all its pages. POSIX reserves the guest range once, with demand-zero backing.
class PageArena {
public:
    PageArena() {
#ifndef _WIN32
        void* mapping = mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (mapping == MAP_FAILED) throw std::bad_alloc();
        base_ = static_cast<std::uint8_t*>(mapping);
#endif
    }

    ~PageArena() {
#ifndef _WIN32
        munmap(base_, kSize);
#endif
    }

    PageArena(const PageArena&) = delete;
    PageArena& operator=(const PageArena&) = delete;

    std::uint8_t* Base() const { return base_; }

    std::uint8_t* Allocate(GuestAddress address, std::size_t size) {
#ifdef _WIN32
        (void)address;
        return pages_.emplace_back(AllocatePages(size)).get();
#else
        if (size > kSize - Value(address)) throw std::bad_alloc();
        return base_ + Value(address);
#endif
    }

private:
    std::uint8_t* base_ = nullptr;
#ifdef _WIN32
    std::vector<PageBuffer> pages_;
#else
    static constexpr std::size_t kSize = std::size_t{1} << 32;
#endif
};

}  // namespace fastarm
