#include "inotify_syscalls.h"

#include "guest_path_reader.h"

namespace ogplay::runtime {
void BindAndroidInotifySyscalls(A32SyscallDispatcher& dispatcher, VirtualFileSystem& vfs,
                                memory::AddressSpace& address_space) {
    const auto init = [&vfs](std::uint32_t flags) -> std::int32_t {
        constexpr std::uint32_t kNonblock = 04000, kCloexec = 02000000;
        if (flags & ~(kNonblock | kCloexec)) return -22;
        try {
            return vfs.OpenInotify((flags & kNonblock) != 0, (flags & kCloexec) != 0);
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    };
    dispatcher.Implement(316, [init](const A32SyscallFrame&) { return init(0); });
    dispatcher.Implement(360, [init](const A32SyscallFrame& frame) { return init(frame.arguments[0]); });
    dispatcher.Implement(317, [&vfs, &address_space](const A32SyscallFrame& frame) -> std::int32_t {
        try {
            const auto path = syscall_detail::ReadGuestPath(address_space, frame.arguments[1]);
            return vfs.AddInotifyWatch(static_cast<std::int32_t>(frame.arguments[0]), path, frame.arguments[2]);
        } catch (const memory::MemoryFault&) {
            return -14;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    });
    dispatcher.Implement(318, [&vfs](const A32SyscallFrame& frame) -> std::int32_t {
        try {
            vfs.RemoveInotifyWatch(static_cast<std::int32_t>(frame.arguments[0]),
                                   static_cast<std::int32_t>(frame.arguments[1]));
            return 0;
        } catch (const VfsError& error) {
            return -error.ErrorNumber();
        }
    });
}
}  // namespace ogplay::runtime
