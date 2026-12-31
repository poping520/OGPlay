#include "fastarm/code_memory.h"

#include <cerrno>
#include <system_error>

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

namespace fastarm {
namespace {

class MacCode final : public CodeMemory {
public:
    explicit MacCode(std::size_t size) : size_(size) {
        void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (memory == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "mmap(MAP_JIT)");
        data_ = static_cast<std::byte*>(memory);
    }

    MacCode(const MacCode&) = delete;
    MacCode& operator=(const MacCode&) = delete;

    ~MacCode() override { munmap(data_, size_); }

    std::byte* WriteAddress() noexcept override { return data_; }

    const std::byte* ExecuteAddress() const noexcept override { return data_; }

    std::size_t Size() const noexcept override { return size_; }

    void BeginWrite() noexcept override {
#if !defined(__x86_64__)
        pthread_jit_write_protect_np(0);
#endif
    }

    void EndWrite(std::size_t offset, std::size_t size) noexcept override {
#if !defined(__x86_64__)
        pthread_jit_write_protect_np(1);
#endif
        sys_icache_invalidate(data_ + offset, size);
    }

private:
    std::size_t size_;
    std::byte* data_;
};

}  // namespace

std::unique_ptr<CodeMemory> AllocateCode(std::size_t size) {
    return std::make_unique<MacCode>(size);
}

}  // namespace fastarm
