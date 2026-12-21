#include "compact.h"

#include "reference.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <initializer_list>
#include <vector>

namespace fastarm {
namespace {

// In front of an op in a shape, see kernel_compact.inc.
enum Modifier : std::uint32_t {
    kFromA = 1U << 9,
    kFromB = 1U << 10,
    kFromC = 1U << 11,
};

constexpr std::uint32_t kFrom = kFromA | kFromB | kFromC;
constexpr std::uint32_t kConditionShift = 12;  // of the condition plus one
constexpr std::uint32_t kOpMask = kFromA - 1;
static_assert(static_cast<std::uint32_t>(OpId::Count) <= kOpMask);

constexpr Modifier If(unsigned condition) {
    return static_cast<Modifier>((condition + 1) << kConditionShift);
}

struct Shape {
    static constexpr unsigned kMax = 8;

    struct Item {
        constexpr Item(OpId id) : code(static_cast<std::uint32_t>(id)), modifier(false) {}

        constexpr Item(Modifier value) : code(value), modifier(true) {}

        std::uint32_t code;
        bool modifier;
    };

    constexpr Shape(std::initializer_list<Item> items) {
        for (const Item& item : items) {
            codes[count] |= item.code;
            count = static_cast<std::uint8_t>(count + (item.modifier ? 0 : 1));
        }
    }

    std::array<std::uint32_t, kMax + 1> codes{};  // ops with their modifiers
    std::uint8_t count = 0;
};

namespace shapes {
using enum OpId;
[[maybe_unused]] constexpr Modifier FROM_A = kFromA;
[[maybe_unused]] constexpr Modifier FROM_B = kFromB;
[[maybe_unused]] constexpr Modifier FROM_C = kFromC;
[[maybe_unused]] constexpr Modifier IF_EQ = If(0);
[[maybe_unused]] constexpr Modifier IF_NE = If(1);
[[maybe_unused]] constexpr Modifier IF_CS = If(2);
[[maybe_unused]] constexpr Modifier IF_CC = If(3);
[[maybe_unused]] constexpr Modifier IF_MI = If(4);
[[maybe_unused]] constexpr Modifier IF_PL = If(5);
[[maybe_unused]] constexpr Modifier IF_VS = If(6);
[[maybe_unused]] constexpr Modifier IF_VC = If(7);
[[maybe_unused]] constexpr Modifier IF_HI = If(8);
[[maybe_unused]] constexpr Modifier IF_LS = If(9);
[[maybe_unused]] constexpr Modifier IF_GE = If(10);
[[maybe_unused]] constexpr Modifier IF_LT = If(11);
[[maybe_unused]] constexpr Modifier IF_GT = If(12);
[[maybe_unused]] constexpr Modifier IF_LE = If(13);
constexpr Shape kAll[] = {
#define FASTARM_SHAPE(...) {__VA_ARGS__},
#include "compact_shapes.def"
#undef FASTARM_SHAPE
};
}  // namespace shapes

constexpr std::uint32_t kNoShape = ~0U;

// Prefix tree of the shapes. Edges are in a hash table; every node has a filter that answers most failing lookups.
class ShapeTree {
public:
    ShapeTree() {
        std::size_t size = 1;
        while (size < std::size(shapes::kAll) * 8)
            size *= 2;
        edges_.resize(size);
        for (std::uint32_t i = 0; i < std::size(shapes::kAll); ++i) {
            const Shape& shape = shapes::kAll[i];
            std::uint32_t node = 0;
            for (unsigned k = 0; k < shape.count; ++k)
                node = Add(node, shape.codes[k]);
            nodes_[node].shape = i;
        }
    }

    // Zero: no shape starts like that.
    [[nodiscard]] std::uint32_t First(std::uint32_t code) const noexcept { return first_[FirstIndex(code)]; }

    // Zero: no shape goes on like that.
    [[nodiscard]] std::uint32_t Next(std::uint32_t node, std::uint32_t code) const noexcept {
        return (nodes_[node].filter >> FilterBit(code) & 1) != 0 ? edges_[Find(node, code)].node : 0;
    }

    [[nodiscard]] std::uint32_t ShapeAt(std::uint32_t node) const noexcept { return nodes_[node].shape; }

private:
    struct Entry {
        std::uint32_t key = 0;
        std::uint32_t node = 0;
    };

    struct Node {
        std::uint64_t filter = 0;  // of the codes that go on
        std::uint32_t shape = kNoShape;
    };

    static std::uint32_t Key(std::uint32_t node, std::uint32_t code) { return node << 16 | code; }

    static std::uint32_t FilterBit(std::uint32_t code) { return code * 0x9E3779B1U >> 26; }

    // The first op of a shape cannot use the result of another one.
    static std::size_t FirstIndex(std::uint32_t code) {
        return (code & kOpMask) | code >> kConditionShift << std::countr_zero(std::uint32_t{kFromA});
    }

    std::uint32_t Add(std::uint32_t node, std::uint32_t code) {
        std::uint32_t& next = node == 0 ? first_[FirstIndex(code)] : edges_[Find(node, code)].node;
        if (next == 0) {
            next = static_cast<std::uint32_t>(nodes_.size());
            if (node != 0) edges_[Find(node, code)].key = Key(node, code);
            nodes_[node].filter |= std::uint64_t{1} << FilterBit(code);
            nodes_.emplace_back();
        }
        return next;
    }

    [[nodiscard]] std::size_t Find(std::uint32_t node, std::uint32_t code) const noexcept {
        const std::uint32_t key = Key(node, code);
        std::size_t i = key * 0x9E3779B97F4A7C15U >> 32 & (edges_.size() - 1);
        while (edges_[i].key != 0 && edges_[i].key != key)
            i = (i + 1) & (edges_.size() - 1);
        return i;
    }

    std::array<std::uint32_t, std::size_t{kFromA} * 16> first_{};
    std::vector<Entry> edges_;
    std::vector<Node> nodes_{1};
};

const ShapeTree& Tree() {
    static const ShapeTree tree;
    return tree;
}

constexpr unsigned kNoRegister = 16;

// Does the result register still have the value of an earlier op behind this one, and that its guest register?
bool KeepsResult(OpId id) {
    using enum OpId;
    switch (id) {
    case UMULL:
    case SMULL:
    case NZ:
    case NZ0:
    case TSTI:
    case TSTI0:
    case SETC:
    case SETCI:
    case STR_I:
    case STRB_I:
    case STRH_I:
    case STR_R:
    case STR1:
    case STP:
    case GROUP_R:
    case GROUP_W:
    case BCC:
    case CBZ:
    case CBNZ:
    case CMP_BCC:
    case CMPI_BCC:
    case TSTI_BCC:
    case GUARD:
    case SKIP:
    case VPUT:
    case VPUT2:
    case VFLAGS:
    case DMB: return true;
    default: return id >= S_LOAD && id <= D_LOAD_A;
    }
}

// The guest register whose value the op leaves in the result register.
unsigned ResultOf(const MicroOp& op) {
    using enum OpId;
    switch (op.id) {
    case LSLR:
    case LSRR:
    case ASRR:
    case RORR:
    case ADDSH:
    case SUBSH:
    case MULXY:
    case MULWY: return kTempRegister;
    case SPLIT:
    case ACCSPLIT: return kNoRegister;
    case LDR_POST:
    case LDRB_POST:
    case LDR_PRE:
    case LDRB_PRE:
    case HIGH:
    case LDR1:
    case MOVI:
    case MOVT:
    case MLA_ACC:
    case ADD_LSL:
    case ORR_LSL:
    case ORR_LSR:
    case EOR_LSR:
    case SUBSI_BCC:
    case LSLSI:
    case LSRSI:
    case ASRSI:
    case LDRH_R:
    case LDR_A:
    case VGET:
    case TLS: return op.a;
    default: return op.id <= LDRSH_I ? op.a : kNoRegister;
    }
}

// Operands that `op` reads from Context::regs, as modifiers. A missing one costs only time.
std::uint32_t Reads(const MicroOp& op) {
    using enum OpId;
    switch (op.id) {
    case CSELI:
    case LSLR:
    case LSRR:
    case ASRR:
    case RORR:
    case ADDSH:
    case SUBSH:
    case UMULL:
    case SMULL:
    case MULXY:
    case MULWY:
    case STP:
    case PUSH2:
    case CMP_BCC:
    case ACCSPLIT:
    case VPUT2:
    case JUMP_TABLE: return op.id == CSELI ? kFromA : kFromA | kFromB;
    case NZ:
    case NZ0:
    case TSTI:
    case TSTI0:
    case SETC:
    case GROUP_R:
    case GROUP_W:
    case GROUP_LDMIA:
    case GROUP_STMIA:
    case GROUP_STMDB:
    case STR1:
    case BXR:
    case GUARD:
    case CBZ:
    case CBNZ:
    case CMPI_BCC:
    case SUBSI_BCC:
    case TSTI_BCC:
    case TBB:
    case TBH:
    case MOVT:
    case VPUT: return kFromA;
    case STR_I:
    case STRB_I:
    case STRH_I:
    case STR_POST:
    case STRB_POST:
    case STR_PRE:
    case STRB_PRE: return kFromA | kFromB;
    case STR_R:
    case MLA_ACC: return kFromA | kFromB | kFromC;
    case MOVCC: return kFromA | kFromC;
    case SPLIT:
    case LDP:
    case POP2: return 0;
    default: break;
    }
    const unsigned arity = kOpArity[static_cast<std::size_t>(op.id)];
    return arity == 3 ? kFromB | kFromC : arity == 2 ? kFromB : 0;
}

constexpr int kAluCost = 16;  // of ALU in place of the op itself, in units of what a modifier saves

// Calls `visit` for the nodes that `next_of` has for the op, with what they save: with all of its modifiers, without any,
// and as ALU if there is no other or `always`.
template <class Next, class Visit>
void ForEachNext(std::uint32_t code, bool alu, bool always, Next next_of, Visit visit) {
    bool found = false;
    const auto look_up = [&](std::uint32_t wanted, int saved) {
        const std::uint32_t next = next_of(wanted);
        if (next == 0) return;
        found = true;
        visit(next, saved);
    };
    look_up(code, std::popcount(code & kFrom) + (code >> kConditionShift != 0 ? 1 : 0));
    if (code > kOpMask) look_up(code & kOpMask, 0);
    if (alu && (always || !found)) look_up(static_cast<std::uint32_t>(OpId::ALU), -kAluCost);
}

}  // namespace

void ChooseShapes(std::span<CompactOp> ops) {
    constexpr std::size_t kMaxOps = 1024 + 32;
    constexpr std::uint32_t kHandler = 64;  // its cost, in the same units
    const ShapeTree& tree = Tree();
    std::array<std::uint32_t, kMaxOps> cost;  // of all from an op on
    std::array<std::uint32_t, kMaxOps> codes;
    std::array<bool, kMaxOps> alu;
    std::array<std::uint16_t, kMaxOps> producers;  // of the result that the modifiers refer to
    assert(ops.size() < kMaxOps);
    unsigned result = kNoRegister;  // guest register that has it
    std::uint16_t producer = 0;
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const MicroOp& op = ops[i].op;
        if (!ops[i].joins) result = kNoRegister;
        const std::uint32_t from =
            (op.a == result ? kFromA : 0) | (op.b == result ? kFromB : 0) | (op.c == result ? kFromC : 0);
        const unsigned condition = ConditionOf(op);
        codes[i] = static_cast<std::uint32_t>(op.id) | (from & Reads(op)) | (condition < 14 ? If(condition) : 0);
        producers[i] = producer;
        alu[i] = AluParameters(op) != 0;
        if (!KeepsResult(op.id)) {
            result = ResultOf(op);
            producer = static_cast<std::uint16_t>(i);
        }
    }
    // The result has to come from the same handler: the slow path does not restore it.
    const auto code_in = [&](std::size_t op, std::size_t start) {
        return producers[op] < start || op == start ? codes[op] & ~kFrom : codes[op];
    };
    cost[ops.size()] = 0;

    struct Path {
        std::uint32_t node;
        std::int32_t saved;
    };

    constexpr std::size_t kMaxPaths = 8;  // of the same ops: they differ only in the modifiers
    std::array<Path, kMaxPaths> paths;
    std::array<Path, kMaxPaths> following;
    for (std::size_t i = ops.size(); i-- > 0;) {
        cost[i] = ~0U;
        std::size_t count = 0;
        ForEachNext(
            code_in(i, i), alu[i], true, [&](std::uint32_t code) { return tree.First(code); },
            [&](std::uint32_t node, int saved) { paths[count++] = {node, saved}; });
        for (std::size_t k = i;;) {
            for (std::size_t p = 0; p < count; ++p) {
                const std::uint32_t shape = tree.ShapeAt(paths[p].node);
                if (shape == kNoShape || cost[k + 1] + kHandler - static_cast<std::uint32_t>(paths[p].saved) >= cost[i])
                    continue;
                cost[i] = cost[k + 1] + kHandler - static_cast<std::uint32_t>(paths[p].saved);
                ops[i].shape = shape;
            }
            if (++k == ops.size() || !ops[k].joins) break;
            std::size_t found = 0;
            for (std::size_t p = 0; p < count; ++p) {
                const Path path = paths[p];
                ForEachNext(
                    code_in(k, i), alu[k], false, [&](std::uint32_t code) { return tree.Next(path.node, code); },
                    [&](std::uint32_t node, int saved) {
                        if (found < kMaxPaths) following[found++] = {node, path.saved + saved};
                    });
            }
            if (found == 0) break;
            std::swap(paths, following);
            count = found;
        }
        assert(cost[i] != ~0U);  // every op has a shape of its own
    }
}

std::uint32_t AluParameters(const MicroOp& op) noexcept {
    // Bits 0-4 amount, 6 invert, 7 use n, 8-13 left shift, 14 add m, 15 carry, 16-21 right shift, 26-31 shift of n & m.
    constexpr std::uint32_t kInvert = 1U << 6;
    constexpr std::uint32_t kN = 1U << 7;
    constexpr std::uint32_t kAddM = 1U << 14;
    constexpr std::uint32_t kCarry = 1U << 15;
    constexpr std::uint32_t kAdd = kN | kAddM | 32U << 26;
    constexpr std::uint32_t kOr = kN | kAddM;
    constexpr std::uint32_t kXor = kN | kAddM | 1U << 26;
    const std::uint32_t amount = op.imm & 31;
    const std::uint32_t left = amount | amount << 8;
    const std::uint32_t right = amount | amount << 16;
    switch (op.id) {
    case OpId::ADD: return kAdd;
    case OpId::SUB: return kAdd | kInvert | kCarry;
    case OpId::AND: return kN | kInvert;
    case OpId::BIC: return kN;
    case OpId::ORR: return kOr;
    case OpId::EOR: return kXor;
    case OpId::ADD_LSL: return kAdd | left;
    case OpId::ORR_LSL: return kOr | left;
    case OpId::ORR_LSR: return kOr | right;
    case OpId::EOR_LSR: return kXor | right;
    case OpId::MOV: return kAddM;
    case OpId::MVN: return kAddM | kInvert;
    case OpId::LSLI: return kAddM | left;
    case OpId::LSRI: return kAddM | right;
    case OpId::ASRI: return kAddM | amount | 32U << 8 | (32 + amount) << 16;
    default: return 0;
    }
}

unsigned ConditionOf(const MicroOp& op) noexcept {
    switch (op.id) {
    case OpId::SKIP: return op.a;
    case OpId::CMP_BCC: return op.c;
    case OpId::MOVCC:
    case OpId::CSELI:
    case OpId::CMPI_BCC:
    case OpId::SUBSI_BCC:
    case OpId::TSTI_BCC: return op.b;
    default: return op.id == OpId::BCC || (op.id >= OpId::VCMPB_S && op.id <= OpId::VCMPBE_D_M) ? op.a : 16;
    }
}

std::uint32_t ConditionMask(unsigned condition) noexcept {
    static const std::array<std::uint16_t, 16> masks = [] {
        std::array<std::uint16_t, 16> all{};
        for (std::uint32_t i = 0; i < 256; ++i)
            all[i >> 4] |= static_cast<std::uint16_t>(ConditionPassed(i >> 4, i << 28) ? 1U << (i & 15) : 0);
        return all;
    }();
    return masks[condition];
}

}  // namespace fastarm
