#include "fastarm/code_memory.h"

#include <system_error>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace fastarm {
namespace {

class WindowsCode final : public CodeMemory {
public:
    explicit WindowsCode(std::size_t size) : size_(size) {
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE,
                                            static_cast<DWORD>(size >> 32), static_cast<DWORD>(size), nullptr);
        if (!mapping) throw std::system_error(GetLastError(), std::system_category(), "CreateFileMappingW");
        write_ = static_cast<std::byte*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, size));
        if (write_)
            execute_ = static_cast<std::byte*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, size));
        const auto error = GetLastError();
        CloseHandle(mapping);
        if (!execute_) {
            if (write_) UnmapViewOfFile(write_);
            throw std::system_error(error, std::system_category(), write_ ? "MapViewOfFile RX" : "MapViewOfFile RW");
        }
    }

    WindowsCode(const WindowsCode&) = delete;
    WindowsCode& operator=(const WindowsCode&) = delete;

    ~WindowsCode() override {
        UnmapViewOfFile(execute_);
        UnmapViewOfFile(write_);
    }

    std::byte* WriteAddress() noexcept override { return write_; }

    const std::byte* ExecuteAddress() const noexcept override { return execute_; }

    std::size_t Size() const noexcept override { return size_; }

    void BeginWrite() noexcept override {}

    void EndWrite(std::size_t offset, std::size_t size) noexcept override {
        FlushInstructionCache(GetCurrentProcess(), execute_ + offset, size);
    }

private:
    const std::size_t size_;
    std::byte *write_{}, *execute_{};
};

}  // namespace

std::unique_ptr<CodeMemory> AllocateCode(std::size_t size) {
    return std::make_unique<WindowsCode>(size);
}

}  // namespace fastarm
