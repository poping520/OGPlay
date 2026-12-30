#pragma once

#include "fastarm/jit.h"

namespace fastarm {

// Platform storage for one JIT cache. The aliases may differ. Use BeginWrite/EndWrite
// around each change and execute only through ExecuteAddress. OS failures throw std::system_error.
[[nodiscard]] std::unique_ptr<CodeMemory> AllocateCode(std::size_t size);

}  // namespace fastarm
