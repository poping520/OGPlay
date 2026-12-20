#pragma once

#include "context.h"
#include "decode.h"

#include <array>
#include <cstdint>

// Operands of the BATCH superinstruction: a run of simple guest instructions executed by one dispatch.
//
// A batch is a sequence of generic elements. Its shape, the sequence of element types, selects the handler; every
// register number, immediate and operation inside an element is plain data, so nothing in it can be mispredicted.
namespace fastarm {

enum class ElementType : std::uint8_t {
    Alu,     // {control, mask, invert, addend}: y = (ror(m, shift) & mask) ^ invert;
             //   d = n + y + addend - ((n & y) << logic)
    Load,    // {control, addend, mask, sign}: d = ((mem[n + (m << shift) + addend] & mask) ^ sign) - sign
    Store,   // {control, addend}
    Branch,  // {control, mask, invert, addend, taken, keep}: sets the flags of d = n - y except those in keep, then
             //   branches if the bit of `taken` selected by NZCV is set. With keep[4], bit 16 above that one is used if
             //   d is zero. Ends the batch; a count slot follows.
};

struct Element {
    ElementType type;
    std::array<std::uint32_t, 6> words;

    [[nodiscard]] unsigned Slots() const { return type == ElementType::Branch ? 3 : 2; }
};

// The elements of one guest instruction. A fault in any of them re-executes the whole instruction, so only the
// temporary may be written before the last load or store.
struct ElementList {
    static constexpr unsigned kMax = 3;
    unsigned count = 0;
    std::array<Element, kMax> items;

    void Add(const Element& element) { items[count++] = element; }
};

// Translates an unconditional instruction that neither sets observable flags nor touches pc.
// Returns false when it has no element form.
[[nodiscard]] bool EncodeElements(const Decoded& insn, ElementList& list);

// The flag effect of a comparison, SUBS or immediate/shifted logical instruction as a branch element that is never
// taken. `carry_live`: the shifter carry-out matters. Returns false when it has no such form.
[[nodiscard]] bool EncodeFlags(const Decoded& insn, bool carry_live, Element& element);

// A branch element that keeps every flag; `condition` 14 is always taken.
[[nodiscard]] Element EncodeBranch(unsigned condition) noexcept;

// A branch element for CBZ or CBNZ.
[[nodiscard]] Element EncodeCompareBranch(std::uint32_t word) noexcept;

// For Element::words[4]: NZCV values that pass a condition.
[[nodiscard]] std::uint32_t ConditionMask(unsigned condition) noexcept;

// Operands of BLOCK for an LDM, STM, or LDRD or STRD with an immediate offset.
struct Block {
    unsigned count;
    bool load;
    std::array<std::uint64_t, 3> slots;
};

[[nodiscard]] Block EncodeBlock(const Decoded& insn) noexcept;

// Index of a shape in the handler table, which lists the shapes in preorder: a prefix comes before its extensions.
[[nodiscard]] std::uint32_t ShapeIndex(const Element* elements, unsigned count) noexcept;

}  // namespace fastarm
