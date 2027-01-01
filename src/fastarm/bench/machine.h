#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace fastarm::bench {

constexpr std::uint32_t kDataBase = 0x20000000;
constexpr std::uint32_t kDataSize = 0x00200000;
constexpr std::uint32_t kStackTop = kDataBase + kDataSize;

using NativeFunction = std::uint32_t (*)(std::uint32_t, std::uint32_t*);

struct Benchmark {
    const char* name;
    const char* kind;
    std::uint32_t entry;
    std::uint32_t check_iterations;
    NativeFunction native;                     // null: the reference interpreter is the oracle
    std::uint64_t budget = ~std::uint64_t{0};  // of each Run
    bool one_call = false;                     // an iteration is a Run from `entry`, and not a loop in the guest
    bool after_vfp = false;                    // the Cpu has run VFP code before
    std::uint32_t fpscr = 0;                   // modes left behind by that
};

struct Outcome {
    bool ok;
    std::uint32_t value;
    std::uint64_t instructions;
    double seconds;
    bool unsupported = false;
};

// Machine owns the guest images and data. Each engine times execution after setting up the registers.
class Engine {
public:
    virtual ~Engine() = default;

    virtual void SetDirectBase(void*) {}
    virtual bool Map(std::uint32_t base, std::uint8_t* pages, std::size_t size, bool writable) = 0;
    virtual void SetFpscr(std::uint32_t value) = 0;
    virtual void Invalidate(std::uint32_t address, std::size_t size) = 0;
    virtual Outcome Execute(const Benchmark& benchmark, std::uint32_t iterations, std::uint32_t exit) = 0;
};

#if FASTARM_BENCH_DYNARMIC
std::unique_ptr<Engine> CreateDynarmic();
#endif

}  // namespace fastarm::bench
