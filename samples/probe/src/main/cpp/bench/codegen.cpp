#include "codegen.h"

#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

namespace bench {

namespace {

constexpr size_t kCodeBytes = 32768;

// A32 encoders. All instructions are unconditional; s registers are numbered 0-31.
uint32_t MovwMovt(bool top, int rd, uint32_t imm) {
    return (top ? 0xe3400000u : 0xe3000000u) | ((imm & 0xf000u) << 4) | (uint32_t)rd << 12 | (imm & 0xfffu);
}

uint32_t Vmov(int sn, int rt) {  // vmov sn, rt
    return 0xee000a10u | (uint32_t)(sn >> 1) << 16 | (uint32_t)rt << 12 | (uint32_t)(sn & 1) << 7;
}

uint32_t Vfp(uint32_t base, int sd, int sn, int sm) {
    return base | (uint32_t)(sd & 1) << 22 | (uint32_t)(sn >> 1) << 16 | (uint32_t)(sd >> 1) << 12 |
           (uint32_t)(sn & 1) << 7 | (uint32_t)(sm & 1) << 5 | (uint32_t)(sm >> 1);
}

uint32_t Vadd(int d, int n, int m) {
    return Vfp(0xee300a00u, d, n, m);
}

uint32_t Vsub(int d, int n, int m) {
    return Vfp(0xee300a40u, d, n, m);
}

uint32_t Vmul(int d, int n, int m) {
    return Vfp(0xee200a00u, d, n, m);
}

uint32_t Vmla(int d, int n, int m) {
    return Vfp(0xee000a00u, d, n, m);
}

uint32_t Vdiv(int d, int n, int m) {
    return Vfp(0xee800a00u, d, n, m);
}

uint32_t Vsqrt(int d, int m) {
    return Vfp(0xeeb10ac0u, d, 0, m);
}

uint32_t Vldr(bool load, int sd, int rn, int offset) {  // offset in bytes
    return (load ? 0xed900a00u : 0xed800a00u) | (uint32_t)(sd & 1) << 22 | (uint32_t)rn << 16 |
           (uint32_t)(sd >> 1) << 12 | (uint32_t)(offset / 4);
}

uint32_t Branch(const uint32_t* from, const uint32_t* to) {
    return 0xea000000u | ((uint32_t)(to - from - 2) & 0x00ffffffu);
}

constexpr uint32_t kReturn = 0xe12fff1eu;  // bx lr

}  // namespace

void Codegen::Constant(int s, float value) {
    uint32_t bits;
    memcpy(&bits, &value, 4);
    Emit(MovwMovt(false, 12, bits & 0xffff));
    Emit(MovwMovt(true, 12, bits >> 16));
    Emit(Vmov(s, 12));
}

// Register plan: s0-s2 result, s3 gain from the stub, s4-s15 temporaries, all caller-saved.
void Codegen::EmitBehaviour(Behaviour behaviour) {
    auto load = [&](int s, int slot) {
        for (int k = 0; k < 3; ++k)
            Emit(Vldr(true, s + k, 0, slot * 16 + k * 4));
    };
    auto scalar = [&](int s, int slot) { Emit(Vldr(true, s, 0, slot * 16 + 12)); };
    load(4, kInPos);
    load(7, kInGoal);
    // delta = goal - pos in s4-s6, or away from the goal; the scalar next to a goal is its lead time.
    for (int k = 0; k < 3; ++k)
        Emit(behaviour == kEvade ? Vsub(4 + k, 4 + k, 7 + k) : Vsub(4 + k, 7 + k, 4 + k));
    if (behaviour == kPursue || behaviour == kWeave) {
        load(7, kInGoalVel);
        scalar(10, kInGoal);
        for (int k = 0; k < 3; ++k)
            Emit(Vmla(4 + k, 7 + k, 10));
    }
    // s11 = 1 / (|delta| + 1)
    Emit(Vmul(11, 4, 4));
    Emit(Vmla(11, 5, 5));
    Emit(Vmla(11, 6, 6));
    Constant(12, 1.0f);
    Emit(Vadd(11, 11, 12));
    Emit(Vsqrt(11, 11));
    Emit(Vdiv(11, 12, 11));
    // desired velocity = direction * speed; the scalar next to the velocity is the cruise speed.
    scalar(13, kInVel);
    Emit(Vmul(11, 11, 13));
    for (int k = 0; k < 3; ++k)
        Emit(Vmul(4 + k, 4 + k, 11));
    if (behaviour == kOrbit || behaviour == kEvade || behaviour == kWeave) {
        // Side force along the actor's axis, scaled by the phase the caller left in its scalar.
        load(7, kInAxis);
        scalar(10, kInAxis);
        Constant(12, behaviour == kOrbit ? 0.9f : behaviour == kEvade ? 1.6f : 0.6f);
        Emit(Vmul(10, 10, 12));
        Emit(Vmul(10, 10, 13));
        for (int k = 0; k < 3; ++k)
            Emit(Vmla(4 + k, 7 + k, 10));
    }
    if (behaviour == kBrake) {
        Constant(12, 0.35f);
        for (int k = 0; k < 3; ++k)
            Emit(Vmul(4 + k, 4 + k, 12));
    }
    // acceleration = (desired - vel) * gain + avoidance
    load(7, kInVel);
    for (int k = 0; k < 3; ++k)
        Emit(Vsub(4 + k, 4 + k, 7 + k));
    load(0, kInAvoid);
    for (int k = 0; k < 3; ++k)
        Emit(Vmla(k, 4 + k, 3));
    for (int k = 0; k < 3; ++k)
        Emit(Vldr(false, k, 1, k * 4));
    Emit(kReturn);
}

void Codegen::EmitIntegrate(float dt) {
    // r0 particle, r1 count. s0 dt, s1 one; fields are addressed by their offset in SpriteParticle.
    Constant(0, dt);
    Constant(1, 1.0f);
    uint32_t* loop = at_;
    auto field = [](size_t offset) { return (int)offset; };
    const int pos = field(offsetof(SpriteParticle, pos)), vel = field(offsetof(SpriteParticle, vel));
    Emit(Vldr(true, 2, 0, field(offsetof(SpriteParticle, age))));
    Emit(Vldr(true, 3, 0, field(offsetof(SpriteParticle, drag))));
    Emit(Vadd(2, 2, 0));
    Emit(Vldr(true, 4, 0, vel));
    Emit(Vmul(3, 3, 0));
    Emit(Vldr(true, 5, 0, vel + 4));
    Emit(Vsub(3, 1, 3));
    Emit(Vldr(true, 6, 0, vel + 8));
    Emit(Vldr(true, 7, 0, field(offsetof(SpriteParticle, lift))));
    Emit(Vldr(false, 2, 0, field(offsetof(SpriteParticle, age))));
    Emit(Vmla(5, 7, 0));
    for (int k = 0; k < 3; ++k) {
        Emit(Vmul(4 + k, 4 + k, 3));
        Emit(Vldr(true, 8, 0, pos + k * 4));
        Emit(Vldr(false, 4 + k, 0, vel + k * 4));
        Emit(Vmla(8, 4 + k, 0));
        Emit(Vldr(false, 8, 0, pos + k * 4));
    }
    Emit(Vldr(true, 9, 0, field(offsetof(SpriteParticle, size))));
    Emit(Vldr(true, 10, 0, field(offsetof(SpriteParticle, grow))));
    Emit(Vldr(true, 11, 0, field(offsetof(SpriteParticle, angle))));
    Emit(Vldr(true, 12, 0, field(offsetof(SpriteParticle, spin))));
    Emit(Vmla(9, 10, 0));
    Emit(Vmul(10, 10, 3));  // Growth slows with drag.
    Emit(Vmla(11, 12, 0));
    Emit(Vldr(false, 9, 0, field(offsetof(SpriteParticle, size))));
    Emit(Vldr(false, 10, 0, field(offsetof(SpriteParticle, grow))));
    Emit(Vldr(false, 11, 0, field(offsetof(SpriteParticle, angle))));
    Emit(0xe2800000u | (uint32_t)sizeof(SpriteParticle));  // add r0, r0, #size
    Emit(0xe2511001u);                                     // subs r1, r1, #1
    uint32_t branch = Branch(at_, loop);
    Emit((branch & 0x0fffffffu) | 0x10000000u);  // bne loop
    Emit(kReturn);
}

static_assert(sizeof(SpriteParticle) < 256, "add immediate");

bool Codegen::Init(int actors) {
    void* memory = mmap(nullptr, kCodeBytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return false;
    code_ = at_ = static_cast<uint32_t*>(memory);
    actors_ = actors;
    for (int b = 0; b < kBehaviourCount; ++b) {
        kernels_[b] = at_;
        EmitBehaviour((Behaviour)b);
    }
    integrate_ = at_;
    EmitIntegrate(1.0f / 60.0f);
    stubs_ = at_;
    if ((size_t)(at_ - code_ + actors * kStubWords) * 4 > kCodeBytes) return false;
    at_ += actors * kStubWords;
    Reset();
    Flush(code_, (int)(at_ - code_));
    patches_ = 0;
    return true;
}

void Codegen::Shutdown() {
    if (code_) munmap(code_, kCodeBytes);
    code_ = nullptr;
}

void Codegen::Reset() {
    uint32_t bits;
    const float gain = 1.0f;
    memcpy(&bits, &gain, 4);
    for (int i = 0; i < actors_; ++i) {
        uint32_t* stub = stubs_ + i * kStubWords;
        stub[0] = MovwMovt(false, 12, bits & 0xffff);
        stub[1] = MovwMovt(true, 12, bits >> 16);
        stub[2] = Vmov(3, 12);
        stub[3] = Branch(stub + 3, kernels_[kSeek]);
        stub[4] = kReturn;
    }
    Flush(stubs_, actors_ * kStubWords);
}

void Codegen::SetBehaviour(int actor, Behaviour behaviour) {
    uint32_t* at = stubs_ + actor * kStubWords + 3;
    uint32_t word = Branch(at, kernels_[behaviour]);
    if (*at == word) return;
    *at = word;
    Flush(at, 1);
}

void Codegen::SetGain(int actor, float gain) {
    uint32_t* at = stubs_ + actor * kStubWords;
    uint32_t bits;
    memcpy(&bits, &gain, 4);
    uint32_t low = MovwMovt(false, 12, bits & 0xffff), high = MovwMovt(true, 12, bits >> 16);
    if (at[0] == low && at[1] == high) return;
    at[0] = low, at[1] = high;
    Flush(at, 3);
}

void Codegen::Flush(uint32_t* from, int words) {
    ++patches_;
    cacheflush((long)from, (long)(from + words), 0);
}

}  // namespace bench
