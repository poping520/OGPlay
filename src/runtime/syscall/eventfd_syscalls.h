#pragma once

#include "ogplay/runtime/syscall/syscall.h"

namespace ogplay::runtime {
void BindAndroidEventFdSyscalls(A32SyscallDispatcher& dispatcher, VirtualFileSystem& vfs);
}  // namespace ogplay::runtime
