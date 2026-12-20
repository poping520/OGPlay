#pragma once

#ifdef OGPLAY_USE_FASTARM
#include "ogplay/cpu/fastarm.h"
#else
#include "ogplay/cpu/dynarmic.h"
#endif

namespace ogplay::cpu {
#ifdef OGPLAY_USE_FASTARM
using GuestCpu = FastArmCpu;
using GuestExecutionContext = FastArmExecutionContext;
#else
using GuestCpu = DynarmicCpu;
using GuestExecutionContext = DynarmicExecutionContext;
#endif
}  // namespace ogplay::cpu
