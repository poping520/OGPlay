#pragma once

#include "fastarm/jit.h"

namespace fastarm {

// macOS arm64 MAP_JIT storage. Each write window is local to the calling thread.
[[nodiscard]] std::unique_ptr<CodeMemory> AllocateCode(std::size_t size);

}  // namespace fastarm
