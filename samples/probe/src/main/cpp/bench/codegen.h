// Run-time code generation, the way Mono and script JITs of the era ran inside games. Steering and
// particle kernels are compiled to VFP code; every actor calls through its own two-word stub, and a
// change of behaviour patches the stub's branch or an inline constant and flushes just those bytes.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "math.h"

namespace bench {

// Vector slots of the steering kernels' input block. Every slot is x, y, z and a scalar.
enum SteerSlot { kInPos, kInVel, kInGoal, kInGoalVel, kInAxis, kInAvoid, kInSlots };

enum Behaviour { kSeek, kPursue, kOrbit, kWeave, kEvade, kBrake, kBehaviourCount };

struct SpriteParticle {
    Vec3 pos, vel;
    float age, life, size, grow, drag, lift, spin, angle;
};

class Codegen {
public:
    // `actors` stubs share the generated kernels; false when the code buffer cannot be mapped.
    bool Init(int actors);
    void Shutdown();
    void Reset();
    void SetBehaviour(int actor, Behaviour behaviour);
    void SetGain(int actor, float gain);

    // out = acceleration of the actor for the input block of kInSlots * 4 floats.
    void Steer(int actor, const float* in, float* out) const {
        reinterpret_cast<void (*)(const float*, float*)>(stubs_ + actor * kStubWords)(in, out);
    }

    // Integrates count particles; the code is generated for the fixed time step.
    void Integrate(SpriteParticle* particles, int count) const {
        if (count > 0) reinterpret_cast<void (*)(SpriteParticle*, int)>(integrate_)(particles, count);
    }

    int TakePatches() {
        int n = patches_;
        patches_ = 0;
        return n;
    }

private:
    static constexpr int kStubWords = 5;  // movw, movt, vmov, b, pad

    void Emit(uint32_t word) { *at_++ = word; }

    void Constant(int s, float value);
    void EmitBehaviour(Behaviour behaviour);
    void EmitIntegrate(float dt);
    void Flush(uint32_t* from, int words);

    uint32_t* code_ = nullptr;
    uint32_t* at_ = nullptr;
    uint32_t* stubs_ = nullptr;
    uint32_t* kernels_[kBehaviourCount] = {};
    uint32_t* integrate_ = nullptr;
    int actors_ = 0, patches_ = 0;
};

}  // namespace bench
