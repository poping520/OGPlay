#include "machine.h"

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>

namespace fastarm::bench {
namespace {

class DynarmicEngine final : public Engine, public Dynarmic::A32::UserCallbacks {
public:
    DynarmicEngine() {
        Dynarmic::A32::UserConfig config{this};
        config.arch_version = Dynarmic::A32::ArchVersion::v7;
        config.always_little_endian = true;
        config.code_cache_size = 64U << 20;
        config.page_table = &write_;
        config.read_page_table = &read_;
        config.detect_misaligned_access_via_page_table = 8 | 16 | 32 | 64;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
        config.check_halt_on_memory_access = true;
        config.enable_cycle_counting = true;
        jit_ = std::make_unique<Dynarmic::A32::Jit>(config);
    }

    bool Map(std::uint32_t base, std::uint8_t* pages, std::size_t size, bool writable) override {
        for (std::size_t offset = 0; offset < size; offset += 4096) {
            read_[(base + offset) >> 12] = pages + offset;
            if (writable) write_[(base + offset) >> 12] = pages + offset;
        }
        return true;
    }

    void SetFpscr(std::uint32_t value) override { jit_->SetFpscr(value); }

    void Invalidate(std::uint32_t address, std::size_t size) override { jit_->InvalidateCacheRange(address, size); }

    Outcome Execute(const Benchmark& benchmark, std::uint32_t iterations, std::uint32_t exit) override {
        auto& regs = jit_->Regs();
        regs = {};
        regs[0] = iterations;
        regs[1] = kDataBase;
        regs[13] = kStackTop;
        const bool thumb = (benchmark.entry & 1) != 0;
        const auto start = std::chrono::steady_clock::now();
        for (std::uint32_t call = benchmark.one_call ? iterations : 1; call != 0 && !failed_; --call) {
            regs[14] = exit;
            regs[15] = benchmark.entry & ~1U;
            jit_->SetCpsr(thumb ? 0x30 : 0x10);
            stopped_ = false;
            do {
                ticks_ = std::min<std::uint64_t>(benchmark.budget, 1ULL << 40);
                jit_->ClearHalt(Dynarmic::HaltReason::UserDefined1);
                (void)jit_->Run();
            } while (!stopped_ && !failed_);
        }
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        return {!failed_ && stopped_ && regs[13] == kStackTop, regs[0], 0, elapsed.count(), unsupported_};
    }

private:
    template <typename T>
    T Read(std::uint32_t address) {
        T value{};
        for (unsigned i = 0; i < sizeof(T); ++i) {
            const auto* page = read_[(address + i) >> 12];
            if (!page) {
                Fail();
                return {};
            }
            reinterpret_cast<std::uint8_t*>(&value)[i] = page[(address + i) & 4095];
        }
        return value;
    }

    template <typename T>
    void Write(std::uint32_t address, T value) {
        for (unsigned i = 0; i < sizeof(T); ++i) {
            auto* page = write_[(address + i) >> 12];
            if (!page) return Fail();
            page[(address + i) & 4095] = reinterpret_cast<const std::uint8_t*>(&value)[i];
        }
    }

    std::optional<std::uint32_t> MemoryReadCode(std::uint32_t address) override { return Read<std::uint32_t>(address); }

    std::uint8_t MemoryRead8(std::uint32_t address) override { return Read<std::uint8_t>(address); }

    std::uint16_t MemoryRead16(std::uint32_t address) override { return Read<std::uint16_t>(address); }

    std::uint32_t MemoryRead32(std::uint32_t address) override { return Read<std::uint32_t>(address); }

    std::uint64_t MemoryRead64(std::uint32_t address) override { return Read<std::uint64_t>(address); }

    void MemoryWrite8(std::uint32_t address, std::uint8_t value) override { Write(address, value); }

    void MemoryWrite16(std::uint32_t address, std::uint16_t value) override { Write(address, value); }

    void MemoryWrite32(std::uint32_t address, std::uint32_t value) override { Write(address, value); }

    void MemoryWrite64(std::uint32_t address, std::uint64_t value) override { Write(address, value); }

    bool PreciseDataFaults() override { return false; }

    void Fail() {
        failed_ = true;
        jit_->HaltExecution();
    }

    void InterpreterFallback(std::uint32_t, std::size_t) override {
        unsupported_ = true;
        Fail();
    }

    void ExceptionRaised(std::uint32_t, Dynarmic::A32::Exception) override {
        unsupported_ = true;
        Fail();
    }

    void CallSVC(std::uint32_t immediate) override {
        if (immediate == 1) {
            ++jit_->Regs()[0];
            return;
        }
        stopped_ = true;
        jit_->HaltExecution();
    }

    void AddTicks(std::uint64_t count) override { ticks_ = count > ticks_ ? 0 : ticks_ - count; }

    std::uint64_t GetTicksRemaining() override { return ticks_; }

    using PageTable = std::array<std::uint8_t*, Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>;
    PageTable read_{};
    PageTable write_{};
    std::uint64_t ticks_ = 0;
    bool stopped_ = false;
    bool failed_ = false;
    bool unsupported_ = false;
    std::unique_ptr<Dynarmic::A32::Jit> jit_;
};

}  // namespace

std::unique_ptr<Engine> CreateDynarmic() {
    return std::make_unique<DynarmicEngine>();
}

}  // namespace fastarm::bench
