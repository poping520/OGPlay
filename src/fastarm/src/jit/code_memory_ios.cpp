#include "fastarm/code_memory.h"

#include <cerrno>
#include <stdexcept>
#include <string>
#include <system_error>

#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <sys/mman.h>
#include <unistd.h>

namespace fastarm {
namespace {

class IosCode final : public CodeMemory {
public:
    explicit IosCode(std::size_t size) : size_(size) {
        const std::size_t page = getpagesize();
        if (size > SIZE_MAX - (page - 1)) throw std::system_error(EOVERFLOW, std::generic_category(), "JIT allocation");
        mapped_ = (size + page - 1) / page * page;

        void* rw = mmap(nullptr, mapped_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (rw == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "mmap(JIT RW)");

        // Share the pages (copy = false) at a second address that never becomes writable again.
        vm_address_t rx = 0;
        vm_prot_t current, maximum;
        const auto result =
            vm_remap(mach_task_self(), &rx, mapped_, 0, VM_FLAGS_ANYWHERE | VM_FLAGS_RANDOM_ADDR, mach_task_self(),
                     reinterpret_cast<vm_address_t>(rw), false, &current, &maximum, VM_INHERIT_NONE);
        if (result != KERN_SUCCESS) {
            munmap(rw, mapped_);
            throw std::runtime_error(std::string("vm_remap(JIT): ") + mach_error_string(result));
        }
        if (mprotect(reinterpret_cast<void*>(rx), mapped_, PROT_READ | PROT_EXEC) != 0) {
            const int error = errno;
            munmap(reinterpret_cast<void*>(rx), mapped_);
            munmap(rw, mapped_);
            throw std::system_error(error, std::generic_category(), "mprotect(JIT RX)");
        }
        write_ = static_cast<std::uint32_t*>(rw);
        execute_ = reinterpret_cast<std::uint32_t*>(rx);
    }

    IosCode(const IosCode&) = delete;
    IosCode& operator=(const IosCode&) = delete;

    ~IosCode() override {
        munmap(execute_, mapped_);
        munmap(write_, mapped_);
    }

    std::uint32_t* WriteAddress() noexcept override { return write_; }

    const std::uint32_t* ExecuteAddress() const noexcept override { return execute_; }

    std::size_t Size() const noexcept override { return size_; }

    void BeginWrite() noexcept override {}

    void EndWrite(std::size_t offset, std::size_t size) noexcept override {
        sys_icache_invalidate(execute_ + offset / 4, size);
    }

private:
    std::size_t size_, mapped_;
    std::uint32_t *write_, *execute_;
};

}  // namespace

std::unique_ptr<CodeMemory> AllocateCode(std::size_t size) {
    return std::make_unique<IosCode>(size);
}

}  // namespace fastarm
