#include "kernels.h"

extern "C" const std::uint32_t fastarm_arm64_families[][2];
extern "C" const std::uint32_t fastarm_arm64_batches[];
extern "C" const std::uint32_t fastarm_arm64_blocks[];
extern "C" const std::uint32_t fastarm_arm64_vfp_s[];
extern "C" const std::uint32_t fastarm_arm64_vfp_d[];
extern "C" const std::uint32_t fastarm_arm64_vfp_blocks[];
extern "C" const std::uint32_t fastarm_arm64_neon[];
extern "C" void fastarm_arm64_run(fastarm::Context* context);

namespace fastarm {
namespace {

// Word layout: handler offset from fa_base, imm32.
std::uint64_t Encode(const MicroOp& op) noexcept {
    if (op.id == OpId::BATCH) return fastarm_arm64_batches[op.imm];
    if (op.id == OpId::BLOCK) return fastarm_arm64_blocks[op.imm];
    const std::uint32_t check = op.prepared ? 4 : 0;  // skips that of VFP_ENVIRONMENT
    const auto with_imm = [&](std::uint32_t handler) { return (handler + check) | std::uint64_t{op.imm} << 32; };
    if (op.id == OpId::NEON) return with_imm(fastarm_arm64_neon[op.a | op.b << 8]);
    if (op.id == OpId::VGROUP_S) return with_imm(fastarm_arm64_vfp_s[op.a | op.b << 8]);
    if (op.id == OpId::VGROUP_D) return with_imm(fastarm_arm64_vfp_d[op.a | op.b << 8]);
    if (op.id >= OpId::VBLOCK_LD && op.id <= OpId::VBLOCK_STD) {
        const auto kind = static_cast<unsigned>(op.id) - static_cast<unsigned>(OpId::VBLOCK_LD);
        return with_imm(fastarm_arm64_vfp_blocks[kind * FA_VFP_BLOCK_MAX + op.a]);
    }
    const auto id = static_cast<std::size_t>(op.id);
    const std::uint32_t offset = fastarm_arm64_families[id][0];
    const std::uint32_t size = fastarm_arm64_families[id][1];
    std::uint32_t index = 0;
    const unsigned arity = kOpArity[id];
    if (arity >= 1) index = op.a;
    if (arity >= 2) index = (index << 4) | op.b;
    if (arity >= 3) index = (index << 4) | op.c;
    const std::uint32_t stride = size >> (4 * arity);
    return with_imm(offset + index * stride + (kFloatOp[id] ? FA_VFP_PADDING : 0));
}

}  // namespace

const Kernel& Arm64Kernel() noexcept {
    static constexpr Kernel kKernel{true, Encode, fastarm_arm64_run};
    return kKernel;
}

}  // namespace fastarm
