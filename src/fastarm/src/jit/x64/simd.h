#pragma once

#include "architecture.h"
#include "neon.h"

#include <xbyak/xbyak.h>

#include <algorithm>
#include <array>
#include <initializer_list>
#include <stdexcept>
#include <vector>

namespace fastarm::jit::x64 {
using namespace Xbyak;

// x86 condition codes, in opcode order.
enum class Cc { O, NO, B, AE, E, NE, BE, A, S, NS, P, NP, L, GE, LE, G };

struct Forward {
    // At most six branches share a target (three inputs, product and sum in VMLA).
    struct Field {
        std::uint16_t end;
        std::uint8_t width;
    };

    std::array<Field, 6> fields;
    unsigned count = 0;
};

struct VectorExit {
    Forward fail;
    bool rollback = false;
};

struct SimdEmitter : CodeGenerator {
    using CodeGenerator::CodeGenerator;

    void Refer(Forward& to, unsigned width) {
        static_assert(kMaxTraceBytes <= UINT16_MAX);
        if (to.count == to.fields.size()) throw std::logic_error("too many forward branches");
        db(std::uint64_t{0}, width);
        to.fields[to.count++] = {static_cast<std::uint16_t>(getSize()), static_cast<std::uint8_t>(width)};
    }

    void JccOpcode(Cc cc, bool large) {
        if (large) db(0x0F);
        db((large ? 0x80 : 0x70) + static_cast<int>(cc));
    }

    void Jump(Cc cc, Forward& to, bool large = false) {
        JccOpcode(cc, large);
        Refer(to, large ? 4 : 1);
    }

    void Resolve(const Forward& to) {
        for (unsigned i = 0; i < to.count; ++i) {
            const auto [end, width] = to.fields[i];
            const auto disp = getSize() - end;
            if (width == 1 && disp > 127) throw std::logic_error("short branch out of range");
            rewrite(end - width, disp, width);
        }
    }

    struct View {
        std::uint64_t words = 0;
        unsigned age = 0;
        bool checked = false;  // no subnormal F32 lanes in this view
    };

    std::array<View, 5> views{};
    unsigned age = 0;
    unsigned pinned = 0;

    void Forget() {
        if (age) views = {};
        age = 0;
    }

    Address File(unsigned first) const { return ptr[rbx + FA_CTX_VFP + 4 * first]; }

    // XMM0..4 are write-through. Bind all sources before the destination,
    // so even a change of width may reuse a source register on the last use.
    Xmm Bind(unsigned first, bool wide, bool read) {
        const auto mask = std::uint64_t{wide ? 3U : 1U} << first;
        unsigned oldest = pinned;
        for (unsigned i = 0; i < views.size(); ++i) {
            auto& v = views[i];
            if (v.words == mask) {
                v.age = ++age;
                return Xmm(i);
            }
            if (v.words & mask) v = {};
            if (i >= pinned && v.age < views[oldest].age) oldest = i;
        }
        views[oldest] = {mask, ++age};
        const Xmm reg(oldest);
        if (read) {
            if (wide)
                vmovsd(reg, File(first));
            else
                vmovss(reg, File(first));
        }
        return reg;
    }

    void Store(unsigned first, bool wide, Xmm reg) {
        views[reg.getIdx()].checked = false;
        if (wide)
            vmovsd(File(first), reg);
        else
            vmovss(File(first), reg);
    }

    using Mask = std::array<std::uint8_t, 16>;

    struct LiteralUse {
        unsigned end;
        unsigned index;
        unsigned trailing;
    };

    std::vector<Mask> literals;
    std::vector<LiteralUse> literal_uses;

    static Mask Splat(std::uint64_t value, unsigned bits = 32) {
        Mask bytes;
        for (unsigned i = 0; i < 16; ++i)
            bytes[i] = static_cast<std::uint8_t>(value >> ((8 * i) % bits));
        return bytes;
    }

    // RIP is relative to the instruction end, including any immediate after disp32.
    void WithLiteral(const Mask& bytes, auto emit, unsigned trailing = 0) {
        const auto index = static_cast<unsigned>(std::find(literals.begin(), literals.end(), bytes) - literals.begin());
        if (index == literals.size()) literals.push_back(bytes);
        emit(ptr[rip]);
        literal_uses.push_back({static_cast<unsigned>(getSize()), index, trailing});
    }

    void AndLiteral(Xmm dst, Xmm src, const Mask& bytes) {
        WithLiteral(bytes, [&](const Address& a) { vpand(dst, src, a); });
    }

    void Literals() {
        for (const auto& use : literal_uses)
            rewrite(use.end - use.trailing - 4, getSize() + use.index * sizeof(Mask) - use.end, 4);
        for (const auto& bytes : literals)
            db(bytes.data(), bytes.size());
    }

    // A source stays live for the instruction even if an overlapping view
    // supersedes its cache entry. XMM5 is scratch and never a live-in.
    unsigned busy = 0;

    void Keep(std::initializer_list<Xmm> regs) {
        busy = 0;
        for (auto r : regs)
            busy |= 1U << r.getIdx();
    }

    Xmm Temp(bool result = false) {
        unsigned slot = 5;
        if (result || (busy & 32)) {
            for (unsigned i = 0; i < views.size(); ++i)
                if (!(busy & (1U << i)) && (slot == 5 || views[i].age < views[slot].age)) slot = i;
        }
        if (busy & (1U << slot)) throw std::logic_error("no free SIMD temporary");
        if (slot != 5) views[slot] = {};
        busy |= 1U << slot;
        return Xmm(slot);
    }

    static std::uint64_t WordsOf(unsigned d, bool q) { return std::uint64_t{q ? 15U : 3U} << (2 * d); }

    Xmm Vector(unsigned d, bool q) {
        const auto mask = WordsOf(d, q);
        for (unsigned i = 0; i < views.size(); ++i) {
            auto& v = views[i];
            if (v.words == mask) {
                v.age = ++age;
                busy |= 1U << i;
                return Xmm(i);
            }
            if (v.words & mask) v = {};
        }
        auto r = Temp(true);
        if (q)
            vmovdqu(r, File(2 * d));
        else
            vmovq(r, File(2 * d));
        if (r != xmm5) views[r.getIdx()] = {mask, ++age};
        return r;
    }

    void Commit(unsigned d, bool q, Xmm r, bool checked = false) {
        const auto mask = WordsOf(d, q);
        for (auto& v : views)
            if (v.words & mask) v = {};
        if (r != xmm5) views[r.getIdx()] = {mask, ++age, checked};
        if (q)
            vmovdqu(File(2 * d), r);
        else
            vmovq(File(2 * d), r);
    }

    void Broadcast(Xmm dst, Xmm src, unsigned bits, unsigned lane = 0) {
        if (lane) vpsrldq(dst, src, static_cast<std::uint8_t>(lane * bits / 8));
        const auto value = lane ? dst : src;
        if (bits == 8) vpbroadcastb(dst, value);
        if (bits == 16) vpbroadcastw(dst, value);
        if (bits == 32) vpbroadcastd(dst, value);
    }

    void Sum(Xmm r, Xmm a, Xmm b, unsigned bits, bool subtract = false) {
        switch (bits) {
        case 8: return subtract ? vpsubb(r, a, b) : vpaddb(r, a, b);
        case 16: return subtract ? vpsubw(r, a, b) : vpaddw(r, a, b);
        case 32: return subtract ? vpsubd(r, a, b) : vpaddd(r, a, b);
        case 64: return subtract ? vpsubq(r, a, b) : vpaddq(r, a, b);
        }
    }

    void CompareLanes(Xmm r, Xmm a, Xmm b, unsigned bits, bool equal) {
        if (bits == 8) return equal ? vpcmpeqb(r, a, b) : vpcmpgtb(r, a, b);
        if (bits == 16) return equal ? vpcmpeqw(r, a, b) : vpcmpgtw(r, a, b);
        if (bits == 32) return equal ? vpcmpeqd(r, a, b) : vpcmpgtd(r, a, b);
        return equal ? vpcmpeqq(r, a, b) : vpcmpgtq(r, a, b);
    }

    void MinMax(Xmm r, Xmm a, Xmm b, unsigned bits, bool u, bool maximum) {
        if (bits == 8) {
            if (u) return maximum ? vpmaxub(r, a, b) : vpminub(r, a, b);
            return maximum ? vpmaxsb(r, a, b) : vpminsb(r, a, b);
        }
        if (bits == 16) {
            if (u) return maximum ? vpmaxuw(r, a, b) : vpminuw(r, a, b);
            return maximum ? vpmaxsw(r, a, b) : vpminsw(r, a, b);
        }
        if (u) return maximum ? vpmaxud(r, a, b) : vpminud(r, a, b);
        return maximum ? vpmaxsd(r, a, b) : vpminsd(r, a, b);
    }

    void Widen(Xmm r, Xmm m, unsigned bits, bool u) {
        if (bits == 8) return u ? vpmovzxbw(r, m) : vpmovsxbw(r, m);
        if (bits == 16) return u ? vpmovzxwd(r, m) : vpmovsxwd(r, m);
        return u ? vpmovzxdq(r, m) : vpmovsxdq(r, m);
    }

    // Select the even or odd lanes without saturation.
    void Narrow(Xmm r, Xmm m, unsigned bits, bool high = false) {
        Mask mask;
        const unsigned bytes = bits / 8;
        for (unsigned i = 0; i < 16; ++i)
            mask[i] = static_cast<std::uint8_t>(i < 8 ? i + (i / bytes + high) * bytes : 128);
        WithLiteral(mask, [&](const Address& a) { vpshufb(r, m, a); });
    }

    void ShiftLanes(Xmm r, Xmm m, unsigned bits, unsigned shift, bool left, bool u) {
        const auto k = static_cast<std::uint8_t>(shift);
        if (bits == 8) {
            if (left)
                vpsllw(r, m, k);
            else
                vpsrlw(r, m, k);
            const unsigned mask = left ? (255U << k) & 255 : 255U >> k;
            AndLiteral(r, r, Splat(mask, 8));
            if (!left && !u) {
                const auto sign = Temp();
                vpxor(sign, sign, sign);
                vpcmpgtb(sign, sign, m);
                AndLiteral(sign, sign, Splat(255 ^ mask, 8));
                vpor(r, r, sign);
            }
        } else if (bits == 16) {
            if (left)
                vpsllw(r, m, k);
            else if (u)
                vpsrlw(r, m, k);
            else
                vpsraw(r, m, k);
        } else if (bits == 32) {
            if (left)
                vpslld(r, m, k);
            else if (u)
                vpsrld(r, m, k);
            else
                vpsrad(r, m, k);
        } else if (left)
            vpsllq(r, m, k);
        else if (u)
            vpsrlq(r, m, k);
        else {
            const auto sign = Temp();
            vpxor(sign, sign, sign);
            vpcmpgtq(sign, sign, m);
            vpsllq(sign, sign, static_cast<std::uint8_t>(64 - k));
            vpsrlq(r, m, k);
            vpor(r, r, sign);
        }
    }

    void ShiftImmediate(const NeonFields& f, Xmm r, Xmm m, bool q) {
        using enum NeonOp;
        const auto op = f.op;
        const bool left = op == ShlImm || op == Sli;
        ShiftLanes(r, m, f.bits, f.shift, left, f.u);
        Keep({r, m});
        if (op == RShr || op == RSra) {
            // Add the last discarded bit after shifting to avoid overflow.
            const auto carry = Temp();
            ShiftLanes(carry, m, f.bits, f.shift - 1, false, true);
            AndLiteral(carry, carry, Splat(1, f.bits));
            Sum(r, r, carry, f.bits);
        }
        Keep({r});
        if (op == Sri || op == Sli) {
            const auto d = Vector(f.d, q);
            const auto part = Temp();
            const auto all = UINT64_MAX >> (64 - f.bits);
            const auto mask = left ? all << f.shift : f.shift == 64 ? 0 : all >> f.shift;
            AndLiteral(part, d, Splat(~mask, f.bits));
            vpor(r, r, part);
        }
        if (op == Sra || op == RSra) Sum(r, r, Vector(f.d, q), f.bits);
    }

    // Sign extend just the low byte of each shift count. For byte and
    // halfword vectors work on one sub-lane of each dword per iteration.
    void Variable(const NeonFields& f, Xmm r, Xmm n, Xmm m) {
        using enum NeonOp;
        const unsigned bits = f.bits;
        const bool wide = bits == 64;
        for (unsigned pos = 0; pos < 32; pos += bits) {
            Keep({r, n, m});
            const auto count = Temp(), value = Temp(), tmp = Temp();
            vpslld(count, n, static_cast<std::uint8_t>(24 - pos));
            vpsrad(count, count, 24);
            if (wide) {
                vpshufd(count, count, 0x88);
                vpmovsxdq(count, count);
            }
            if (bits < 32) {
                vpslld(value, m, static_cast<std::uint8_t>(32 - bits - pos));
                if (f.u)
                    vpsrld(value, value, static_cast<std::uint8_t>(32 - bits));
                else
                    vpsrad(value, value, static_cast<std::uint8_t>(32 - bits));
            } else
                vmovaps(value, m);
            // Left shifts with a negative count yield zero. Retain only the
            // low 'bits' of each result, then merge with the other sub-lanes.
            if (wide)
                vpsllvq(tmp, value, count);
            else
                vpsllvd(tmp, value, count);
            if (!pos)
                vmovaps(r, tmp);
            else {
                vpslld(tmp, tmp, static_cast<std::uint8_t>(pos));
                vpor(r, r, tmp);
            }
            vpxor(tmp, tmp, tmp);
            vpcmpgtd(tmp, tmp, count);
            vpand(value, value, tmp);
            if (f.op == RShl) {
                // ~count is k-1 for a right shift by k.
                vpxor(count, count, tmp);
            } else {
                vpxor(tmp, tmp, tmp);
                Sum(count, tmp, count, wide ? 64 : 32, true);
            }
            if (wide) {
                if (!f.u) {
                    vpsrad(tmp, value, 31);
                    vpshufd(tmp, tmp, 0xF5);
                    vpxor(value, value, tmp);
                }
                vpsrlvq(value, value, count);
                if (!f.u) vpxor(value, value, tmp);
            } else if (f.u)
                vpsrlvd(value, value, count);
            else
                vpsravd(value, value, count);
            if (f.op == RShl) {
                AndLiteral(count, value, Splat(1, wide ? 64 : 32));
                if (wide) {
                    vpsrlq(value, value, 1);
                    if (!f.u) {
                        vpsllq(tmp, tmp, 63);
                        vpor(value, value, tmp);
                    }
                } else if (f.u)
                    vpsrld(value, value, 1);
                else
                    vpsrad(value, value, 1);
                Sum(value, value, count, wide ? 64 : 32);
            }
            if (pos) vpslld(value, value, static_cast<std::uint8_t>(pos));
            vpor(r, r, value);
            if (pos + bits < 32) AndLiteral(r, r, Splat((1U << (pos + bits)) - 1));
        }
    }

    void Resize(const NeonFields& f, Xmm r) {
        using enum NeonOp;
        const auto op = f.op;
        const unsigned b = f.bits;
        if (op == MovN || op == ShrN || op == AddHN || op == SubHN) {
            auto m = Vector(f.m, true);
            if (op == AddHN || op == SubHN) {
                Sum(r, Vector(f.n, true), m, 2 * b, op == SubHN);
                m = r;
            }
            const auto shift = op == ShrN ? f.shift : b;
            if ((op == ShrN && f.round) || ((op == AddHN || op == SubHN) && f.u)) {
                const auto bias = Temp();
                WithLiteral(Splat(1ULL << (shift - 1), 2 * b), [&](const Address& a) { vmovdqu(bias, a); });
                Sum(r, m, bias, 2 * b);
                m = r;
            }
            if (op == ShrN) {
                ShiftLanes(r, m, 2 * b, shift, false, true);
                m = r;
            }
            Narrow(r, m, b, op == AddHN || op == SubHN);
            Commit(f.d, false, r);
            return;
        }
        if (op == PadDL || op == PadAL) {
            const bool q = f.bits * f.count == 64;
            const auto m = Vector(f.m, q), odd = Temp();
            Narrow(r, m, b);
            Narrow(odd, m, b, true);
            Widen(r, r, b, f.u);
            Widen(odd, odd, b, f.u);
            Sum(r, r, odd, b * 2);
            if (op == PadAL) Sum(r, r, Vector(f.d, q), b * 2);
            Commit(f.d, q, r);
            return;
        }
        const auto y = Temp();
        const auto m = Vector(f.m, false);
        if (f.scalar) Broadcast(y, m, b, f.shift);
        Widen(y, f.scalar ? y : m, b, f.u);
        Keep({r, y});
        if (op == Shll)
            ShiftLanes(r, y, 2 * b, f.shift, true, true);
        else {
            const bool wide = op == AddW || op == SubW;
            auto n = Vector(f.n, wide);
            if (!wide) {
                Widen(r, n, b, f.u);
                n = r;
            }
            if (op == Abdl || op == Abal) {
                Sum(r, n, y, 2 * b, true);
                const auto sign = Temp();
                vpxor(sign, sign, sign);
                CompareLanes(sign, sign, r, 2 * b, false);
                vpxor(r, r, sign);
                Sum(r, r, sign, 2 * b, true);
            } else if (op == Mlal || op == Mlsl || op == Mull) {
                if (b == 8) vpmullw(r, n, y);
                if (b == 16) vpmulld(r, n, y);
                if (b == 32) {
                    if (f.u)
                        vpmuludq(r, n, y);
                    else
                        vpmuldq(r, n, y);
                }
            } else
                Sum(r, n, y, b * 2, op == SubL || op == SubW);
        }
        Keep({r});
        if (op == Abal || op == Mlal || op == Mlsl) Sum(r, Vector(f.d, true), r, b * 2, op == Mlsl);
        Commit(f.d, true, r);
    }

    void Unpack(Xmm dst, Xmm a, Xmm b, unsigned bits, bool high) {
        if (bits == 8) return high ? vpunpckhbw(dst, a, b) : vpunpcklbw(dst, a, b);
        if (bits == 16) return high ? vpunpckhwd(dst, a, b) : vpunpcklwd(dst, a, b);
        if (bits == 32) return high ? vpunpckhdq(dst, a, b) : vpunpckldq(dst, a, b);
        return high ? vpunpckhqdq(dst, a, b) : vpunpcklqdq(dst, a, b);
    }

    void Separate(Xmm even, Xmm odd, Xmm a, Xmm b, unsigned bits, bool q) {
        if (bits == 32 && q) {
            vshufps(even, a, b, 0x88);
            vshufps(odd, a, b, 0xDD);
        } else if (!q) {
            vpunpcklqdq(even, a, b);
            Narrow(odd, even, bits, true);
            Narrow(even, even, bits);
        } else {
            const auto tmp = Temp();
            Narrow(even, a, bits);
            Narrow(tmp, b, bits);
            vpunpcklqdq(even, even, tmp);
            Narrow(odd, a, bits, true);
            Narrow(tmp, b, bits, true);
            vpunpcklqdq(odd, odd, tmp);
        }
    }

    void Permute(const NeonFields& f, Xmm r, Xmm m, bool q) {
        const auto d = Vector(f.d, q);
        if (f.op == NeonOp::Swp) {
            Commit(f.m, q, d);
            Commit(f.d, q, m);
            return;
        }
        const auto s = Temp(true);
        if (f.op == NeonOp::Zip) {
            Unpack(r, d, m, f.bits, false);
            if (q)
                Unpack(s, d, m, f.bits, true);
            else
                vpsrldq(s, r, 8);
        } else {
            Separate(r, s, d, m, f.bits, q);
            if (f.op == NeonOp::Trn) {
                // Even/odd lanes now occupy consecutive halves. Interleave them.
                Keep({r, s});
                const auto tmp = Temp();
                for (auto v : {r, s}) {
                    vpsrldq(tmp, v, q ? 8 : 4);
                    Unpack(v, v, tmp, f.bits, false);
                }
            }
        }
        Commit(f.d, q, r);
        Commit(f.m, q, s);
    }

    void Count(const NeonFields& f, Xmm r, Xmm m) {
        // Fill all bits below the highest set bit, then count the inverse.
        const unsigned b = f.bits;
        const auto tmp = Temp();
        if (f.op != NeonOp::Cnt) {
            if (f.op == NeonOp::Cls) {
                vpxor(tmp, tmp, tmp);
                CompareLanes(tmp, tmp, m, b, false);
                vpxor(r, m, tmp);
            } else
                vmovaps(r, m);
            for (unsigned k = 1; k < b; k *= 2) {
                ShiftLanes(tmp, r, b, k, false, true);
                vpor(r, r, tmp);
            }
            vpcmpeqd(tmp, tmp, tmp);
            vpxor(r, r, tmp);
            m = r;
        }
        const Mask pop = {0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4};
        const auto lut = Temp();
        WithLiteral(pop, [&](const Address& a) { vmovdqu(lut, a); });
        vpsrlw(tmp, m, 4);
        AndLiteral(tmp, tmp, Splat(15, 8));
        AndLiteral(r, m, Splat(15, 8));
        vpshufb(tmp, lut, tmp);
        vpshufb(r, lut, r);
        vpaddb(r, r, tmp);
        if (b >= 16) {
            WithLiteral(Splat(1, 8), [&](const Address& a) { vpmaddubsw(r, r, a); });
            if (b == 32) WithLiteral(Splat(1, 16), [&](const Address& a) { vpmaddwd(r, r, a); });
        }
        if (f.op == NeonOp::Cls) {
            vpcmpeqd(tmp, tmp, tmp);
            Sum(r, r, tmp, b);
        }
    }

    void Integer(const NeonFields& f, Xmm r, Xmm n, Xmm m, bool q) {
        using enum NeonOp;
        const auto op = f.op;
        const unsigned b = f.bits;
        switch (op) {
        case Add:
        case Sub: return Sum(r, n, m, b, op == Sub);
        case Max:
        case Min: return MinMax(r, n, m, b, f.u, op == Max);
        case PAdd:
        case PMin:
        case PMax: {
            auto odd = Temp();
            Separate(r, odd, n, m, b, false);
            if (op == PAdd) return Sum(r, r, odd, b);
            return MinMax(r, r, odd, b, f.u, op == PMax);
        }
        case Mul:
        case Mla:
        case Mls:
            if (b == 8) {
                const auto high = Temp(), other = Temp();
                vpsrlw(high, n, 8);
                vpsrlw(other, m, 8);
                vpmullw(high, high, other);
                vpsllw(high, high, 8);
                vpmullw(r, n, m);
                AndLiteral(r, r, Splat(255, 16));
                vpor(r, r, high);
            } else if (b == 16)
                vpmullw(r, n, m);
            else
                vpmulld(r, n, m);
            Keep({r});
            if (op != Mul) Sum(r, Vector(f.d, q), r, b, op == Mls);
            break;
        case Abd:
        case Aba: {
            auto lo = Temp();
            MinMax(lo, n, m, b, f.u, false);
            MinMax(r, n, m, b, f.u, true);
            Sum(r, r, lo, b, true);
            if (op == Aba) Sum(r, r, Vector(f.d, q), b);
            break;
        }
        case HAdd:
        case HSub:
        case RHAdd: {
            // floor((a+b)/2) = (a&b) + ((a^b)>>1).
            // Subtraction instead uses (a&~b) - ceil((a^b)/2).
            const auto common = Temp(), diff = Temp();
            vpxor(diff, n, m);
            if (op == HSub) {
                vpandn(common, m, n);
                ShiftLanes(r, diff, b, 1, false, f.u);
                AndLiteral(diff, diff, Splat(1, b));
                Sum(r, r, diff, b);
            } else {
                if (op == RHAdd)
                    vpor(common, n, m);
                else
                    vpand(common, n, m);
                ShiftLanes(r, diff, b, 1, false, f.u);
            }
            Sum(r, common, r, b, op != HAdd);
            break;
        }
        case Shl:
        case RShl: return Variable(f, r, n, m);
        case Eq: return CompareLanes(r, n, m, b, true);
        case Gt:
        case Ge:
            if (f.u) {
                MinMax(r, n, m, b, true, true);
                CompareLanes(r, r, op == Ge ? n : m, b, true);
                if (op == Gt) Invert(r, r);
            } else {
                CompareLanes(r, op == Gt ? n : m, op == Gt ? m : n, b, false);
                if (op == Ge) Invert(r, r);
            }
            break;
        case Test: {
            auto zero = Temp();
            vpxor(zero, zero, zero);
            vpand(r, n, m);
            CompareLanes(r, r, zero, b, true);
            Invert(r, r);
            break;
        }
        case EqZ:
        case GeZ:
        case GtZ:
        case LeZ:
        case LtZ: {
            vpxor(r, r, r);
            const bool reverse = op == GeZ || op == LtZ;
            CompareLanes(r, reverse ? r : m, reverse ? m : r, b, op == EqZ);
            if (op == LeZ || op == GeZ) Invert(r, r);
            break;
        }
        case Neg: vpxor(r, r, r); return Sum(r, r, m, b, true);
        case Abs:
            if (b == 8) return vpabsb(r, m);
            if (b == 16) return vpabsw(r, m);
            return vpabsd(r, m);
        case Cnt:
        case Clz:
        case Cls: return Count(f, r, m);
        case Mvn: return Invert(r, m);
        case And: return vpand(r, n, m);
        case Bic: return vpandn(r, m, n);
        case Orr: return vpor(r, n, m);
        case Eor: return vpxor(r, n, m);
        case Orn: Invert(r, m); return vpor(r, r, n);
        case Bsl:
        case BitInsert:
        case Bif: {
            const auto d = Vector(f.d, q);
            const auto mask = op == Bsl ? d : m;
            const auto yes = op == Bif ? d : n;
            const auto no = op == Bsl ? m : op == Bif ? n : d;
            vpxor(r, yes, no);
            vpand(r, r, mask);
            vpxor(r, r, no);
            break;
        }
        case Ext:
            if (q)
                vpalignr(r, m, n, static_cast<std::uint8_t>(f.shift));
            else {
                vpunpcklqdq(r, n, m);
                vpsrldq(r, r, static_cast<std::uint8_t>(f.shift));
            }
            break;
        case Rev: {
            Mask mask;
            for (unsigned i = 0; i < 16; ++i)
                mask[i] = static_cast<std::uint8_t>(i ^ ((f.shift - b) / 8));
            WithLiteral(mask, [&](const Address& a) { vpshufb(r, m, a); });
            break;
        }
        case FAbs: return AndLiteral(r, m, Splat(0x7FFFFFFF));
        case FNeg: return WithLiteral(Splat(0x80000000), [&](const Address& a) { vpxor(r, m, a); });
        default: throw std::logic_error("unexpected NEON integer operation");
        }
    }

    void Invert(Xmm r, Xmm m) {
        auto ones = Temp();
        vpcmpeqd(ones, ones, ones);
        vpxor(r, m, ones);
    }

    static bool NeedsNeon(NeonOp op) {
        using enum NeonOp;
        return (op >= FAdd && op <= FPMin) || (op >= FGtZ && op <= FLtZ) || op == FromFixed || op == ToFixed;
    }

    void Reject(Xmm mask, VectorExit& exit) {
        vptest(mask, mask);
        Jump(Cc::NE, exit.fail, true);
    }

    void CheckInput(Xmm v, Xmm tmp, VectorExit& exit) {
        if (v != xmm5 && views[v.getIdx()].checked) return;
        // For u = 2*abs(bits), u + 0x7f000000 (signed) exceeds
        // 0x7f000000 exactly when 0 < u < 2*FLT_MIN.
        const auto bias = Splat(0x7F000000);
        vpslld(tmp, v, 1);
        WithLiteral(bias, [&](const Address& a) { vpaddd(tmp, tmp, a); });
        WithLiteral(bias, [&](const Address& a) { vpcmpgtd(tmp, tmp, a); });
        Reject(tmp, exit);
        if (v != xmm5) views[v.getIdx()].checked = true;
    }

    void CheckResult(Xmm r, Xmm n, Xmm m, bool product, VectorExit& exit) {
        // Rotating the unsigned range puts NaNs and magnitudes <= FLT_MIN
        // above the same signed threshold. Zero needs a second check.
        const auto mask = Temp(), zero = Temp(), valid = Temp();
        vpslld(mask, r, 1);
        WithLiteral(Splat(0x7EFFFFFE), [&](const Address& a) { vpaddd(mask, mask, a); });
        WithLiteral(Splat(0x7DFFFFFE), [&](const Address& a) { vpcmpgtd(mask, mask, a); });
        Forward done;
        vptest(mask, mask);
        Jump(Cc::E, done);
        vpxor(zero, zero, zero);
        vcmpps(valid, r, zero, 0);
        if (product) {
            // Every suspect result must be zero AND have a zero factor.
            vptest(valid, mask);
            Jump(Cc::AE, exit.fail, true);
            vcmpps(valid, n, zero, 0);
            vcmpps(zero, m, zero, 0);
            vpor(valid, valid, zero);
        }
        vptest(valid, mask);
        Jump(Cc::AE, exit.fail, true);
        Resolve(done);
    }

    void Convert(const NeonFields& f, Xmm r, Xmm m, VectorExit& exit) {
        const auto tmp = Temp();
        if (f.op == NeonOp::FromFixed) {
            if (f.u) {
                // Two exact 16-bit conversions. Only the addition can round.
                vpsrld(tmp, m, 16);
                AndLiteral(r, m, Splat(65535));
                vcvtdq2ps(tmp, tmp);
                vcvtdq2ps(r, r);
                WithLiteral(Splat(0x47800000), [&](const Address& a) { vmulps(tmp, tmp, a); });
                vaddps(r, tmp, r);
            } else
                vcvtdq2ps(r, m);
            if (f.shift) WithLiteral(Splat((127 - f.shift) << 23), [&](const Address& a) { vmulps(r, r, a); });
        } else {
            CheckInput(m, tmp, exit);
            if (f.u) {
                vpxor(tmp, tmp, tmp);
                vcmpps(tmp, m, tmp, 0x11);  // LT_OQ allows -0
                Reject(tmp, exit);
            }
            AndLiteral(tmp, m, Splat(0x7FFFFFFF));
            WithLiteral(
                Splat((158 - f.shift) << 23), [&](const Address& a) { vcmpps(tmp, tmp, a, 0x15); },
                1);  // NLT_UQ, including NaNs
            Reject(tmp, exit);
            if (f.shift) WithLiteral(Splat((127 + f.shift) << 23), [&](const Address& a) { vmulps(tmp, m, a); });
            vcvttps2dq(r, f.shift ? tmp : m);
        }
    }

    void Float(const NeonFields& f, Xmm r, Xmm n, Xmm m, bool q, VectorExit& exit) {
        using enum NeonOp;
        const auto op = f.op;
        // D can be a scalar view or the result of a previous shuffle.
        // Duplicate its low half before any packed test or FP operation.
        if (!q) {
            vmovddup(m, m);
            if (op <= FPMin && m != n) vmovddup(n, n);
        }
        if (op == FromFixed || op == ToFixed) return Convert(f, r, m, exit);
        const bool product = op == FMul || op == FMla || op == FMls;
        if (product) {
            vstmxcsr(ptr[rbx + FA_CTX_HOST_FPSR]);
            exit.rollback = true;
        }
        CheckInput(m, r, exit);
        if (op <= FPMin && m != n) CheckInput(n, r, exit);
        if (op == FPAdd || op == FPMax || op == FPMin) {
            auto a = Temp(), b = Temp();
            vunpcklps(a, n, m);
            vpshufd(b, a, 0xEE);
            vmovddup(a, a);
            n = a;
            m = b;
            Keep({r, n, m});
        }
        if (product) {
            vmulps(r, n, m);
            CheckResult(r, n, m, true, exit);
            if (op == FMul) return;
            Keep({r});
            const auto d = Vector(f.d, q);
            if (!q) vmovddup(d, d);
            CheckInput(d, Temp(), exit);
            if (op == FMla)
                vaddps(r, d, r);
            else
                vsubps(r, d, r);
        } else if (op == FAdd || op == FPAdd)
            vaddps(r, n, m);
        else if (op == FSub || op == FAbd)
            vsubps(r, n, m);
        else if (op == FMax || op == FPMax || op == FMin || op == FPMin) {
            const auto tmp = Temp();
            vcmpps(tmp, n, m, 3);  // UNORD_Q before MAXPS/MINPS: qNaN must not set IE
            Reject(tmp, exit);
            if (op == FMax || op == FPMax) {
                vmaxps(tmp, n, m);
                vmaxps(r, m, n);
                vpand(r, r, tmp);
            } else {
                vminps(tmp, n, m);
                vminps(r, m, n);
                vpor(r, r, tmp);
            }
            return;
        } else {
            if (op == FACge || op == FACgt) {
                const auto tmp = Temp();
                AndLiteral(tmp, n, Splat(0x7FFFFFFF));
                AndLiteral(r, m, Splat(0x7FFFFFFF));
                n = tmp;
                m = r;
            } else if (op >= FGtZ) {
                n = m;
                vpxor(r, r, r);
                m = r;
            }
            // EQ_OQ is quiet. The ordered inequalities signal on any NaN.
            const auto pred = op == FEq || op == FEqZ                  ? 0
                              : op == FLtZ                             ? 1
                              : op == FLeZ                             ? 2
                              : op == FGe || op == FGeZ || op == FACge ? 0x0D
                                                                       : 0x0E;
            vcmpps(r, n, m, static_cast<std::uint8_t>(pred));
            return;
        }
        Keep({r});
        CheckResult(r, n, m, false, exit);
        if (op == FAbd) AndLiteral(r, r, Splat(0x7FFFFFFF));
    }

    bool Neon(const NeonFields& f, VectorExit& exit) {
        using enum NeonOp;
        const auto op = f.op;
        const bool resize = op == PadDL || op == PadAL || op == Shll || op == MovN || op == ShrN ||
                            (op >= AddL && op <= Mlal) || op == Mlsl || op == Mull;
        if (!resize &&
            !(op == HAdd || op == RHAdd || op == HSub || op == Gt || op == Ge || op == Shl || op == RShl ||
              (op >= Max && op <= Mul) || op == PMax || op == PMin || (op >= PAdd && op <= Bif) ||
              (op >= Shr && op <= Sli) || op == Rev || (op >= Cls && op <= Mvn) || (op >= GtZ && op <= Zip) ||
              op == Ext || (op >= Dup && op <= BicImm) || NeedsNeon(op) || op == FAbs || op == FNeg))
            return false;

        Keep({});
        const bool q = f.bits * f.count == 128;
        const auto r = Temp(true);
        if (resize)
            Resize(f, r);
        else if (op >= Imm && op <= BicImm) {
            if (!f.immediate)
                vpxor(r, r, r);
            else
                WithLiteral(Splat(f.immediate, 64), [&](const Address& a) { vmovdqu(r, a); });
            if (op == OrrImm) vpor(r, r, Vector(f.d, q));
            if (op == BicImm) vpandn(r, r, Vector(f.d, q));
            Commit(f.d, q, r);
        } else {
            auto m = Vector(f.m, q && !f.scalar && op != Dup);
            if (op >= Swp && op <= Zip)
                Permute(f, r, m, q);
            else {
                if (op == Dup)
                    Broadcast(r, m, f.bits, f.shift);
                else if (op >= Shr && op <= Sli)
                    ShiftImmediate(f, r, m, q);
                else {
                    if (f.scalar) {
                        const auto scalar = Temp();
                        Broadcast(scalar, m, f.bits, f.shift);
                        m = scalar;
                        Keep({r, m});
                    }
                    const bool binary = op <= Bif || op == Ext || (op >= FAdd && op <= FPMin);
                    const auto n = binary ? Vector(f.n, q) : m;
                    if (NeedsNeon(op))
                        Float(f, r, n, m, q, exit);
                    else
                        Integer(f, r, n, m, q);
                }
                Commit(f.d, q, r, (op >= FAdd && op <= FMul) || (op >= FMax && op <= FPMin) || op == FromFixed);
            }
        }
        return true;
    }

    void Lane(Xmm reg, const Address& mem, unsigned bytes, unsigned lane, bool load) {
        const auto i = static_cast<std::uint8_t>(lane);
        if (bytes == 1) return load ? vpinsrb(reg, reg, mem, i) : vpextrb(mem, reg, i);
        if (bytes == 2) return load ? vpinsrw(reg, reg, mem, i) : vpextrw(mem, reg, i);
        return load ? vpinsrd(reg, reg, mem, i) : vpextrd(mem, reg, i);
    }

    // RCX already points at the checked span. Neither guest nor Context
    // addresses require 16-byte alignment, even for a Q view.
    void Structures(const NeonTransfer& t, bool load) {
        if (!t.single && t.structures == 1) {
            for (unsigned i = 0; i < t.registers;) {
                Keep({});
                const bool q = !((t.d + i) & 1) && i + 1 < t.registers;
                const auto address = ptr[rcx + 8 * i];
                if (load) {
                    auto r = Temp(true);
                    if (q)
                        vmovdqu(r, address);
                    else
                        vmovq(r, address);
                    Commit(t.d + i, q, r);
                } else {
                    auto r = Vector(t.d + i, q);
                    if (q)
                        vmovdqu(address, r);
                    else
                        vmovq(address, r);
                }
                i += q ? 2 : 1;
            }
            return;
        }
        if (!t.single && t.structures == 2) {
            Keep({});
            const bool q = t.registers == 2;
            const unsigned offset = q ? 16 : 8;
            const auto a = Temp(true), b = Temp(true);
            if (load) {
                const auto lo = Temp(), hi = Temp();
                if (q) {
                    vmovdqu(lo, ptr[rcx]);
                    vmovdqu(hi, ptr[rcx + offset]);
                } else {
                    vmovq(lo, ptr[rcx]);
                    vmovq(hi, ptr[rcx + offset]);
                }
                Separate(a, b, lo, hi, 8 * t.bytes, q);
                Commit(t.d, q, a);
                Commit(t.d + t.stride, q, b);
            } else {
                const auto lo = Vector(t.d, q), hi = Vector(t.d + t.stride, q);
                Unpack(a, lo, hi, 8 * t.bytes, false);
                if (q) Unpack(b, lo, hi, 8 * t.bytes, true);
                vmovdqu(ptr[rcx], a);
                if (q) vmovdqu(ptr[rcx + offset], b);
            }
            return;
        }
        for (unsigned i = 0; i < t.structures; ++i) {
            Keep({});
            const unsigned d = t.d + i * t.stride;
            if (t.replicate) {
                const auto r = Temp(true);
                const auto mem = ptr[rcx + t.bytes * i];
                if (t.bytes == 1) vpbroadcastb(r, mem);
                if (t.bytes == 2) vpbroadcastw(r, mem);
                if (t.bytes == 4) vpbroadcastd(r, mem);
                Commit(d, t.registers == 2, r);
            } else {
                auto r = load && !t.single ? Temp(true) : Vector(d, false);
                if (load && !t.single) vpxor(r, r, r);
                for (unsigned j = 0; j < (t.single ? 1 : 8 / t.bytes); ++j)
                    Lane(r, ptr[rcx + t.bytes * (i + j * t.structures)], t.bytes, t.lane + j, load);
                if (load) Commit(d, false, r);
            }
        }
    }
};
}  // namespace fastarm::jit::x64
