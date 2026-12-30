#include "fastarm/code_memory.h"

#include <cerrno>
#include <system_error>

#include <linux/memfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace fastarm {
namespace {

class AndroidCode final : public CodeMemory {
public:
    explicit AndroidCode(std::size_t size) : size_(size) {
        const std::size_t page = getpagesize();
        if (size > SIZE_MAX - (page - 1)) throw std::system_error(EOVERFLOW, std::generic_category(), "JIT allocation");
        mapped_ = (size + page - 1) / page * page;

        // Bionic only exports memfd_create from API 30.
        const int fd = syscall(SYS_memfd_create, "fastarm-jit", MFD_CLOEXEC);
        if (fd < 0) throw std::system_error(errno, std::generic_category(), "memfd_create");
        if (ftruncate(fd, mapped_) != 0) {
            const int error = errno;
            close(fd);
            throw std::system_error(error, std::generic_category(), "ftruncate(fastarm-jit)");
        }

        void* rw = mmap(nullptr, mapped_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (rw == MAP_FAILED) {
            const int error = errno;
            close(fd);
            throw std::system_error(error, std::generic_category(), "mmap(fastarm-jit RW)");
        }
        void* rx = mmap(nullptr, mapped_, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
        const int error = errno;
        close(fd);
        if (rx == MAP_FAILED) {
            munmap(rw, mapped_);
            throw std::system_error(error, std::generic_category(), "mmap(fastarm-jit RX)");
        }
        write_ = static_cast<std::uint32_t*>(rw);
        execute_ = static_cast<std::uint32_t*>(rx);
    }

    AndroidCode(const AndroidCode&) = delete;
    AndroidCode& operator=(const AndroidCode&) = delete;

    ~AndroidCode() override {
        munmap(execute_, mapped_);
        munmap(write_, mapped_);
    }

    std::uint32_t* WriteAddress() noexcept override { return write_; }

    const std::uint32_t* ExecuteAddress() const noexcept override { return execute_; }

    std::size_t Size() const noexcept override { return size_; }

    void BeginWrite() noexcept override {}

    void EndWrite(std::size_t offset, std::size_t size) noexcept override {
        auto* begin = reinterpret_cast<char*>(execute_) + offset;
        __builtin___clear_cache(begin, begin + size);
    }

private:
    std::size_t size_, mapped_;
    std::uint32_t *write_, *execute_;
};

}  // namespace

std::unique_ptr<CodeMemory> AllocateCode(std::size_t size) {
    return std::make_unique<AndroidCode>(size);
}

}  // namespace fastarm
