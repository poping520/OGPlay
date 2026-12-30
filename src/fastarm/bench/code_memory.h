#pragma once

#include "fastarm/jit.h"

namespace fastarm {

std::unique_ptr<CodeMemory> AllocateCode(std::size_t size);

}  // namespace fastarm
