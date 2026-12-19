#include "bench.h"

#include "fastarm/cpu.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace native {
#define GUEST(name) name
#include "guest/mixed.c"
// Clang-format would sort these: the second one relies on nothing from the first.
#include "guest/game.c"
}  // namespace native

namespace fastarm::bench {
namespace {

#include "guest_programs.inc"

constexpr std::uint32_t kDataBase = 0x20000000;
constexpr std::uint32_t kDataSize = 0x00200000;
constexpr std::uint32_t kStackTop = kDataBase + kDataSize;
constexpr std::uint32_t kFootprintBase = 0x00100000;
constexpr std::uint32_t kFootprintFunctions = 2048;
constexpr std::uint32_t kSmallFootprintBase = 0x00180000;
constexpr std::uint32_t kSmallFootprintFunctions = 128;
constexpr std::uint32_t kFootprintBody = 14;
constexpr std::uint32_t kRepeatedFootprintBase = 0x00200000;
constexpr std::uint32_t kRepeats = 16;
constexpr std::uint32_t kShortFunction = kSmallFootprintBase + 4 * (5 + kSmallFootprintFunctions);
constexpr std::uint64_t kTickBudget = 50000;  // what an embedder may run at a time
constexpr std::uint32_t kWideBase = 0x01000000;
constexpr std::uint32_t kWideCopies = 16;
constexpr std::uint32_t kCopyStride = 0x10000;

// ---- C++ twins of guest/micro.s --------------------------------------------------------------------------------

std::uint32_t NativeIntLoop(std::uint32_t n, std::uint32_t*) {
    std::uint32_t a = 1;
    std::uint32_t b = 0x56781234;
    std::uint32_t sum = 0;
    for (; n != 0; --n) {
        a += b;
        b ^= a;
        sum -= a;
        b += n;
        sum += ((a | 0x10) & b) << 3;
        b = std::rotr(b, 7);
    }
    return sum + b;
}

std::uint32_t NativeBranch(std::uint32_t n, std::uint32_t*) {
    std::uint32_t lfsr = 0xACE1;
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    for (; n != 0; --n) {
        const bool carry = (lfsr & 1) != 0;
        lfsr >>= 1;
        if (carry) lfsr ^= 0xB400;
        if ((n & 3) == 0) {
            b += 7;
            if ((lfsr & 4) == 0) a += 1;
        } else if (a > b) {
            a -= lfsr >> 12;
            b += 1;
        } else {
            a += 3;
        }
    }
    return a + (b << 8) + lfsr;
}

std::uint32_t NativeMemSeq(std::uint32_t n, std::uint32_t* m) {
    for (std::uint32_t i = 0; i < 4096; ++i)
        m[i] = i * 17;
    std::uint32_t sum = 0;
    for (; n != 0; --n) {
        for (std::uint32_t i = 0; i < 4096; ++i)
            m[4096 + i] = m[i] + n;
        for (std::uint32_t i = 0; i < 4096; ++i)
            sum += m[4096 + i];
    }
    return sum;
}

std::uint32_t NativeMemRand(std::uint32_t n, std::uint32_t* m) {
    for (std::uint32_t i = 0; i < 0x40000; ++i)
        m[i] = i;
    std::uint32_t x = 1;
    std::uint32_t sum = 0;
    for (; n != 0; --n) {
        x = x * 0x19660D + 0x3C6EF35F;
        std::uint32_t& slot = m[x >> 14];
        sum ^= slot;
        slot += sum;
        sum += reinterpret_cast<const std::uint8_t*>(m)[x >> 12];
    }
    return sum;
}

std::uint32_t NativeCall(std::uint32_t n, std::uint32_t*) {
    std::uint32_t r = 0;
    for (; n != 0; --n) {
        r += n;
        const std::uint32_t saved = r + 1;
        r = (r ^ (n << 2)) + saved - n;
        // framed() leaves r1 = n.
        r = (n & 1) == 0 ? r + n : r ^ (n << 2);
    }
    return r;
}

using NativeFunction = std::uint32_t (*)(std::uint32_t, std::uint32_t*);

struct Benchmark {
    const char* name;
    const char* kind;
    std::uint32_t entry;
    std::uint32_t check_iterations;
    NativeFunction native;                     // null: the reference interpreter is the oracle
    std::uint64_t budget = ~std::uint64_t{0};  // of each Run
    bool one_call = false;                     // an iteration is a Run from `entry`, and not a loop in the guest
};

constexpr Benchmark kBenchmarks[] = {
    {"int_loop", "simple integer loop", k_micro_int_loop, 1000, NativeIntLoop},
    {"branch", "conditional branches, half unpredictable", k_micro_branch, 5000, NativeBranch},
    {"mem_seq", "sequential load/store", k_micro_mem_seq, 3, NativeMemSeq},
    {"mem_rand", "random load/store in 1 MiB", k_micro_mem_rand, 5000, NativeMemRand},
    {"call", "direct, framed and indirect calls", k_micro_call, 1000, NativeCall},
    {"fib", "recursion", k_mixed_fib, 3, native::mixed_fib},
    {"crc32", "table lookup", k_mixed_crc32, 3, native::mixed_crc32},
    {"sort", "quicksort", k_mixed_sort, 3, native::mixed_sort},
    {"matmul", "integer matrix product", k_mixed_matmul, 2, native::mixed_matmul},
    {"sha1", "hash block function", k_mixed_sha1, 20, native::mixed_sha1},
    {"switch", "byte-code loop with jump table", k_mixed_switch, 5000, native::mixed_switch},
    {"mixed", "all of the compiled programs above", k_mixed_all, 2, native::mixed_all},
    {"game", "compiled game frame, 2.5k instructions", k_game_frames, 3, native::game_frames},
    {"game-wide", "entity updates of 16 copies of the game, 40k instructions", kWideBase, 2, nullptr},
    {"footprint", "2048 distinct functions, 35k instructions", kFootprintBase, 2, nullptr},
    {"footprint-s", "128 distinct functions, 2k instructions", kSmallFootprintBase, 20, nullptr},
    {"footprint-r", "footprint with every function 16 times in a row", kRepeatedFootprintBase, 3, nullptr},
    {"mixed-50k", "mixed in runs of 50000 instructions", k_mixed_all, 2, native::mixed_all, kTickBudget},
    {"entry", "embedder calls a function of 15 instructions", kShortFunction, 100, nullptr, kTickBudget, true},
};

// ---- Guest machine ---------------------------------------------------------------------------------------------

struct FreeDeleter {
    void operator()(std::uint8_t* pointer) const { std::free(pointer); }
};

using PageBuffer = std::unique_ptr<std::uint8_t, FreeDeleter>;

PageBuffer AllocatePages(std::size_t size) {
    // 16 KiB: the host page size of Apple devices.
    auto* pointer = static_cast<std::uint8_t*>(std::aligned_alloc(0x4000, size));
    std::memset(pointer, 0, size);
    return PageBuffer(pointer);
}

// Straight-line functions with random registers and operations, so few handlers and branches repeat.
// Each function is followed by repeats - 1 copies.
std::vector<std::uint32_t> BuildFootprint(std::uint32_t functions, std::uint32_t repeats = 1) {
    std::vector<std::uint32_t> words;
    const auto branch = [&](std::uint32_t opcode, std::size_t target) {
        words.push_back(
            opcode | ((static_cast<std::uint32_t>(target) - static_cast<std::uint32_t>(words.size()) - 2) & 0xFFFFFF));
    };
    const std::size_t main_size = 4 + std::size_t{functions};
    words.push_back(0xE52DE004);  // push {lr}
    words.push_back(0xE1A0C000);  // mov r12, r0
    for (std::uint32_t i = 0; i < functions; ++i) {
        branch(0xEB000000, main_size + 1 + std::size_t{i} * (kFootprintBody + 1));
    }
    words.push_back(0xE25CC001);  // subs r12, r12, #1
    branch(0x1A000000, 2);
    words.push_back(0xE49DF004);  // pop {pc}
    std::uint32_t seed = 12345;
    const auto random = [&seed](std::uint32_t limit) {
        seed = seed * 1103515245 + 12345;
        return (seed >> 16) % limit;
    };
    for (std::uint32_t i = 0; i < functions; ++i) {
        if (i % repeats != 0) {
            for (std::uint32_t j = 0; j <= kFootprintBody; ++j)
                words.push_back(words[words.size() - kFootprintBody - 1]);
            continue;
        }
        for (std::uint32_t j = 0; j < kFootprintBody; ++j) {
            // r0 and r2-r11 are free; r1 stays the data pointer.
            const auto reg = [&random] {
                const std::uint32_t r = random(11);
                return r == 0 ? 0U : r + 1;
            };
            constexpr std::uint32_t kOps[] = {0xE0800000, 0xE0400000, 0xE0200000, 0xE1800000, 0xE0000000, 0xE1C00000};
            const std::uint32_t operands = (reg() << 12);
            switch (random(8)) {
            case 0:
            case 1:
            case 2: words.push_back(kOps[random(6)] | (reg() << 16) | operands | reg()); break;
            case 3: words.push_back(0xE0800000 | (reg() << 16) | operands | ((1 + random(30)) << 7) | reg()); break;
            case 4: words.push_back(0xE2800000 | (reg() << 16) | operands | random(256)); break;
            case 5: words.push_back(0xE1A00000 | operands | ((1 + random(30)) << 7) | (random(4) << 5) | reg()); break;
            case 6: words.push_back(0xE5910000 | operands | (random(512) * 4)); break;
            default: words.push_back(0xE5810000 | operands | (random(512) * 4)); break;
            }
        }
        words.push_back(0xE12FFF1E);  // bx lr
    }
    return words;
}

// The game at kWideBase + 64 KiB * (1 + copy), moved there by hand, and a driver that gives every copy its own world
// and then updates one entity of each in turn: compiled code with a large working set.
std::vector<std::uint32_t> BuildWideGame() {
    constexpr std::uint32_t kWorldSize = 0x8000;
    constexpr std::uint32_t kEntityCount = 96;
    constexpr std::size_t kStride = kCopyStride / 4;
    std::vector<std::uint32_t> words(kStride * (1 + kWideCopies));
    for (std::uint32_t copy = 0; copy < kWideCopies; ++copy) {
        std::uint32_t* const image = words.data() + kStride * (1 + copy);
        std::copy(std::begin(kGuestImage), std::end(kGuestImage), image);
        const std::uint32_t delta = kWideBase + kCopyStride * (1 + copy) - kGuestBase;
        for (const std::uint32_t index : kGameAbsoluteWords) {
            std::uint32_t& word = image[index];
            const bool movt = (word & 0x0FF00000) == 0x03400000;
            if (movt) {
                const std::uint32_t high = (((word >> 4) & 0xF000) | (word & 0xFFF)) + (delta >> 16);
                word = (word & 0xFFF0F000) | ((high & 0xF000) << 4) | (high & 0xFFF);
            } else {
                word += delta;
            }
        }
    }
    std::uint32_t next = 0;
    const auto emit = [&](std::uint32_t word) { words[next++] = word; };
    const auto calls = [&](std::uint32_t set_argument, std::uint32_t function) {
        for (std::uint32_t copy = 0; copy < kWideCopies; ++copy) {
            emit(set_argument);
            emit(0xE2851000 | (copy * kWorldSize >> 12) | 10 << 8);  // add r1, r5, #(copy * 32 KiB)
            const std::uint32_t target = kWideBase + kCopyStride * (1 + copy) + (function - kGuestBase);
            emit(0xEB000000 | (((target - (kWideBase + 4 * next) - 8) >> 2) & 0xFFFFFF));
        }
    };
    emit(0xE92D4070);                  // push {r4, r5, r6, lr}
    emit(0xE1A04000);                  // mov r4, r0
    emit(0xE1A05001);                  // mov r5, r1
    calls(0xE3A00000, k_game_frames);  // mov r0, #0: no frames, only the setup
    const std::uint32_t frame = next;
    emit(0xE3A06000);  // mov r6, #0
    const std::uint32_t entity = next;
    calls(0xE1A00006, k_game_entity);  // mov r0, r6
    const auto branch = [&](std::uint32_t opcode, std::uint32_t target) {
        emit(opcode | ((target - next - 2) & 0xFFFFFF));
    };
    emit(0xE2866001);  // add r6, r6, #1
    emit(0xE3560000 | kEntityCount);
    branch(0x1A000000, entity);
    emit(0xE2544001);  // subs r4, r4, #1
    branch(0x1A000000, frame);
    emit(0xE8BD8070);  // pop {r4, r5, r6, pc}; r0 is the result of the last update
    return words;
}

class Machine {
public:
    explicit Machine(Backend backend)
        : code_(AllocatePages(kCodeSize)), footprint_(AllocatePages(kFootprintSize)),
          small_footprint_(AllocatePages(kFootprintSize)), repeated_(AllocatePages(kFootprintSize)),
          wide_(AllocatePages(kWideSize)), data_(AllocatePages(kDataSize)),
          cpu_(memory_, nullptr, {.backend = backend}) {
        std::memcpy(code_.get(), kGuestImage, sizeof(kGuestImage));
        std::vector<std::uint32_t> words = BuildFootprint(kFootprintFunctions);
        std::memcpy(footprint_.get(), words.data(), words.size() * 4);
        words = BuildFootprint(kSmallFootprintFunctions);
        std::memcpy(small_footprint_.get(), words.data(), words.size() * 4);
        words = BuildFootprint(kFootprintFunctions, kRepeats);
        std::memcpy(repeated_.get(), words.data(), words.size() * 4);
        words = BuildWideGame();
        std::memcpy(wide_.get(), words.data(), words.size() * 4);
        const Permission code = Permission::Read | Permission::Execute;
        ok_ = memory_.Map(GuestAddress{kGuestBase}, code_.get(), kCodeSize, code) &&
              memory_.Map(GuestAddress{kFootprintBase}, footprint_.get(), kFootprintSize, code) &&
              memory_.Map(GuestAddress{kSmallFootprintBase}, small_footprint_.get(), kFootprintSize, code) &&
              memory_.Map(GuestAddress{kRepeatedFootprintBase}, repeated_.get(), kFootprintSize, code) &&
              memory_.Map(GuestAddress{kWideBase}, wide_.get(), kWideSize, code) &&
              memory_.Map(GuestAddress{kDataBase}, data_.get(), kDataSize, Permission::Read | Permission::Write);
    }

    struct Outcome {
        bool ok;
        std::uint32_t value;
        std::uint64_t instructions;
        double seconds;
    };

    void ClearData() { std::memset(data_.get(), 0, kDataSize); }

    Outcome Execute(const Benchmark& benchmark, std::uint32_t iterations) {
        CpuState& state = cpu_.State();
        state = {};
        state.regs[0] = iterations;
        state.regs[1] = kDataBase;
        state.regs[13] = kStackTop;
        state.regs[14] = kGuestBase;  // svc #0
        state.regs[15] = benchmark.entry;
        const auto start = std::chrono::steady_clock::now();
        RunResult result;
        std::uint64_t executed = 0;
        for (std::uint32_t call = benchmark.one_call ? iterations : 1; call != 0; --call) {
            state.regs[14] = kGuestBase;
            state.regs[15] = benchmark.entry;
            do {
                result = cpu_.Run(benchmark.budget);
                executed += result.executed;
            } while (result.reason == StopReason::BudgetExhausted);
            if (result.reason != StopReason::SupervisorCall) break;
        }
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        return {ok_ && result.reason == StopReason::SupervisorCall && state.regs[13] == kStackTop, state.regs[0],
                executed, elapsed.count()};
    }

    [[nodiscard]] const CpuStats& Stats() const { return cpu_.Stats(); }

private:
    static constexpr std::size_t kCodeSize = 0x8000;
    static constexpr std::size_t kFootprintSize = 0x30000;
    static constexpr std::size_t kWideSize = std::size_t{kCopyStride} * (1 + kWideCopies);

    AddressSpace memory_;
    PageBuffer code_;
    PageBuffer footprint_;
    PageBuffer small_footprint_;
    PageBuffer repeated_;
    PageBuffer wide_;
    PageBuffer data_;
    Cpu cpu_;
    bool ok_ = false;
};

// GHz from a chain of dependent one-cycle additions.
double MeasureClock() {
    double best = 0;
#if defined(__aarch64__)
    for (int round = 0; round < 8; ++round) {
        constexpr std::uint64_t kIterations = 4'000'000;
        std::uint64_t count = kIterations;
        std::uint64_t x = 0;
        const auto start = std::chrono::steady_clock::now();
        __asm__ volatile("1:\n"
                         ".rept 16\n add %1, %1, #1\n .endr\n"
                         "subs %0, %0, #1\n b.ne 1b\n"
                         : "+r"(count), "+r"(x)
                         :
                         : "cc");
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        best = std::max(best, static_cast<double>(kIterations) * 16 / elapsed.count() / 1e9);
    }
#endif
    return best;
}

template <typename... Arguments>
std::string Format(const char* format, Arguments... arguments) {
    char buffer[256];
    std::snprintf(buffer, sizeof(buffer), format, arguments...);
    return buffer;
}

double Median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

}  // namespace

Options ParseOptions(int argc, const char* const* argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--quick") {
            options.compare_backends = false;
        } else if (argument == "--seconds" && i + 1 < argc) {
            options.seconds = std::max(0.01, std::atof(argv[++i]));
        } else if (argument == "--repeats" && i + 1 < argc) {
            options.repeats = std::max(1, std::atoi(argv[++i]));
        } else if (!argument.starts_with("-")) {
            options.filter = argument;
        }
    }
    return options;
}

bool Run(const Options& options, const std::function<void(const std::string&)>& print) {
    std::vector<Backend> backends{DefaultBackend()};
    if (options.compare_backends) {
        for (const Backend backend : {Backend::TailCall, Backend::ComputedGoto, Backend::Reference}) {
            if (IsBackendAvailable(backend)) backends.push_back(backend);
        }
    }
    bool all_ok = true;
    Machine oracle(Backend::Reference);
    const PageBuffer native_memory = AllocatePages(kDataSize);
    auto* const native_words = reinterpret_cast<std::uint32_t*>(native_memory.get());

    print(Format("host clock %.2f GHz; median of %d runs of %.2f s; MIPS = retired guest instructions / us",
                 MeasureClock(), options.repeats, options.seconds));
    std::string header = Format("%-12s", "benchmark");
    for (const Backend backend : backends)
        header += Format(" %10s", BackendName(backend));
    print(header + "   best  cyc/insn  x native");

    for (const Benchmark& benchmark : kBenchmarks) {
        if (std::string(benchmark.name).find(options.filter) == std::string::npos) continue;
        std::string line = Format("%-12s", benchmark.name);
        std::string details;
        bool first = true;
        for (const Backend backend : backends) {
            Machine machine(backend);
            // Correctness at a small size, against the oracle of this benchmark.
            const std::uint32_t check = benchmark.check_iterations;
            oracle.ClearData();
            const Machine::Outcome reference = oracle.Execute(benchmark, check);
            const Machine::Outcome checked = machine.Execute(benchmark, check);
            bool ok = checked.ok && reference.ok && checked.value == reference.value &&
                      checked.instructions == reference.instructions;
            if (benchmark.native != nullptr) ok = ok && checked.value == benchmark.native(check, native_words);

            // Calibrate, then time.
            std::uint32_t iterations = check;
            Machine::Outcome outcome = checked;
            while (outcome.seconds < options.seconds / 8 && iterations < (1U << 30)) {
                iterations *= 2;
                outcome = machine.Execute(benchmark, iterations);
            }
            iterations =
                static_cast<std::uint32_t>(std::clamp(iterations * options.seconds / outcome.seconds, 1.0, 4e9));
            std::vector<double> rates;
            for (int i = 0; i < options.repeats; ++i) {
                outcome = machine.Execute(benchmark, iterations);
                ok = ok && outcome.ok;
                rates.push_back(static_cast<double>(outcome.instructions) / outcome.seconds / 1e6);
            }
            const double median = Median(rates);
            line += Format(" %10.1f", median);
            if (first) {
                const double clock = MeasureClock();
                double ratio = 0;
                if (benchmark.native != nullptr) {
                    const auto start = std::chrono::steady_clock::now();
                    const std::uint32_t expected = benchmark.native(iterations, native_words);
                    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
                    ok = ok && expected == outcome.value;
                    ratio = static_cast<double>(outcome.instructions) / median / 1e6 / elapsed.count();
                }
                details = Format(" %6.0f  %8.2f  %8.1f", *std::max_element(rates.begin(), rates.end()),
                                 clock * 1000 / median, ratio);
                first = false;
            }
            if (!ok) {
                all_ok = false;
                details += Format("  WRONG RESULT (%s)", BackendName(backend));
            }
        }
        print(line + details);
    }
    print(all_ok ? "results verified" : "RESULTS WRONG");
    return all_ok;
}

}  // namespace fastarm::bench
