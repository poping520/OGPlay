#pragma once

#include "ogplay/hal/clock.h"

#include <optional>
#include <system_error>
#include <probe_dual.hpp>

namespace ios_probe {
enum class Mode { Toggle, Dual, MapJit };

// The probe runs one Jit synchronously on the UIKit thread.
inline Mode mode{};
inline std::uint64_t compile_ns{};

class CodeMemory {
public:
    explicit CodeMemory(size_t size) : size_(size), mode_(mode) {
        if (mode_ == Mode::Dual) {
            dual_.emplace(size);
            return;
        }
        const bool jit = mode_ == Mode::MapJit;
        void* memory = mmap(nullptr, size, PROT_READ | PROT_EXEC | (jit ? PROT_WRITE : 0),
                            MAP_PRIVATE | MAP_ANON | (jit ? MAP_JIT : 0), -1, 0);
        if (memory == MAP_FAILED) {
            throw std::system_error(errno, std::generic_category(), "mmap code");
        }
        base_ = static_cast<uint32_t*>(memory);
    }

    ~CodeMemory() {
        if (!dual_) munmap(base_, size_);
    }

    uint32_t* ptr() const { return dual_ ? dual_->xptr() : base_; }

    uint32_t* wptr() const { return dual_ ? dual_->wptr() : base_; }

    void protect() { SetProtection(PROT_READ | PROT_EXEC); }

    void unprotect() { SetProtection(PROT_READ | PROT_WRITE); }

    void invalidate(uint32_t* address, size_t bytes) { sys_icache_invalidate(address, bytes); }

private:
    void SetProtection(int protection) {
        if (mode_ == Mode::Toggle && mprotect(base_, size_, protection) != 0) {
            throw std::system_error(errno, std::generic_category(), protection & PROT_WRITE ? "RW" : "RX");
        }
    }

    size_t size_;
    Mode mode_;
    uint32_t* base_{};
    std::optional<oaknut::DualCodeBlock> dual_;
};
}  // namespace ios_probe
