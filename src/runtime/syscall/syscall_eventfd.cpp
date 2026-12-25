#include "eventfd_syscalls.h"

#include <chrono>
#include <limits>
#include <mutex>

namespace ogplay::runtime {
namespace {

// Linux 3.4 fs/eventfd.c: userspace writes leave UINT64_MAX reserved for
// kernel-side overflow. The open description owns NONBLOCK, not this object.
class EventFdInstance final : public VfsDescriptorObject {
public:
    EventFdInstance(VirtualFileSystem& vfs, std::uint32_t initial, bool semaphore)
        : vfs_(vfs), count_(initial), semaphore_(semaphore) {}

    std::size_t Read(std::span<std::byte> destination, const VfsIoContext& context) override {
        if (destination.size() < 8) throw VfsError(22, "eventfd read buffer is too small");
        for (;;) {
            const auto generation = vfs_.PipeReadinessGeneration();
            {
                std::unique_lock lock(mutex_);
                if (count_ > 0) {
                    const auto value = semaphore_ ? 1 : count_;
                    count_ -= value;
                    for (unsigned i = 0; i < 8; ++i)
                        destination[i] = std::byte((value >> (8U * i)) & 255U);
                    lock.unlock();
                    vfs_.NotifyReadiness();
                    return 8;
                }
                if (context.non_blocking) throw VfsError(11, "eventfd counter is empty");
            }
            if (context.Interrupted()) throw VfsError::RestartableInterrupt("eventfd read interrupted");
            vfs_.WaitPipeReadiness(generation, std::chrono::milliseconds(10));
        }
    }

    std::size_t Write(std::span<const std::byte> source, const VfsIoContext& context) override {
        if (source.size() < 8) throw VfsError(22, "eventfd write buffer is too small");
        std::uint64_t value{};
        for (unsigned i = 0; i < 8; ++i)
            value |= std::uint64_t{std::to_integer<unsigned char>(source[i])} << (8U * i);
        if (value == kMax) throw VfsError(22, "eventfd write value is reserved");
        for (;;) {
            const auto generation = vfs_.PipeReadinessGeneration();
            {
                std::unique_lock lock(mutex_);
                if (kMax - count_ > value) {
                    count_ += value;
                    lock.unlock();
                    vfs_.NotifyReadiness();
                    return 8;
                }
                if (context.non_blocking) throw VfsError(11, "eventfd counter is full");
            }
            if (context.Interrupted()) throw VfsError::RestartableInterrupt("eventfd write interrupted");
            vfs_.WaitPipeReadiness(generation, std::chrono::milliseconds(10));
        }
    }

    std::uint32_t PollEvents() const override {
        std::scoped_lock lock(mutex_);
        return (count_ > 0 ? 1U : 0U) | (count_ < kMax - 1 ? 2U : 0U) | (count_ == kMax ? 4U : 0U);
    }

    std::optional<std::uint32_t> StatMode() const override { return 0600; }

    std::string_view ProcLinkName() const override { return "[eventfd]"; }

    void OnLastClose() noexcept override { vfs_.NotifyReadiness(); }

private:
    static constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
    VirtualFileSystem& vfs_;
    mutable std::mutex mutex_;
    std::uint64_t count_;
    const bool semaphore_;
};

}  // namespace

void BindAndroidEventFdSyscalls(A32SyscallDispatcher& dispatcher, VirtualFileSystem& vfs) {
    const auto create = [&vfs](std::uint32_t initial, std::uint32_t flags) -> std::int32_t {
        constexpr std::uint32_t kSemaphore = 1, kNonblock = 04000, kCloexec = 02000000;
        if (flags & ~(kSemaphore | kNonblock | kCloexec)) return -22;
        try {
            const auto fd = vfs.OpenObject(std::make_shared<EventFdInstance>(vfs, initial, (flags & kSemaphore) != 0),
                                           {.read = true, .write = true, .non_blocking = (flags & kNonblock) != 0});
            if (flags & kCloexec) vfs.SetCloseOnExec(fd, true);
            return fd;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    };
    dispatcher.Implement(351, [create](const A32SyscallFrame& frame) { return create(frame.arguments[0], 0); });
    dispatcher.Implement(
        356, [create](const A32SyscallFrame& frame) { return create(frame.arguments[0], frame.arguments[1]); });
}

}  // namespace ogplay::runtime
