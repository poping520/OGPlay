#include "kernels.h"

extern "C" const std::uint32_t fastarm_arm64_families[][2];
extern "C" const std::uint32_t fastarm_arm64_batches[];
extern "C" const std::uint32_t fastarm_arm64_blocks[];
extern "C" void fastarm_arm64_run(fastarm::Context* context);

namespace fastarm {
namespace {

// Word layout: handler offset from fa_base, imm32.
std::uint64_t Encode(const MicroOp& op) noexcept {
    if (op.id == OpId::BATCH) return fastarm_arm64_batches[op.imm];
    if (op.id == OpId::BLOCK) return fastarm_arm64_blocks[op.imm];
    const auto id = static_cast<std::size_t>(op.id);
    const std::uint32_t offset = fastarm_arm64_families[id][0];
    const std::uint32_t size = fastarm_arm64_families[id][1];
    std::uint32_t index = 0;
    const unsigned arity = kOpArity[id];
    if (arity >= 1) index = op.a;
    if (arity >= 2) index = (index << 4) | op.b;
    if (arity >= 3) index = (index << 4) | op.c;
    const std::uint32_t stride = size >> (4 * arity);
    return (offset + index * stride) | (std::uint64_t{op.imm} << 32);
}

}  // namespace

const Kernel& Arm64Kernel() noexcept {
    static constexpr Kernel kKernel{true, Encode, fastarm_arm64_run};
    return kKernel;
}

}  // namespace fastarm
