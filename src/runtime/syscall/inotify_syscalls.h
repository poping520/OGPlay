#pragma once

#include "ogplay/runtime/syscall/syscall.h"

namespace ogplay::runtime {
void BindAndroidInotifySyscalls(A32SyscallDispatcher& dispatcher, VirtualFileSystem& vfs,
                                memory::AddressSpace& address_space);
}  // namespace ogplay::runtime
