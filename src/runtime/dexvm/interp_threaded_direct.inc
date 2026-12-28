// These lambdas execute only prechecked FastCode. A miss must not write a
// result, consume another tick, or change the faulting dex pc.
const auto binary = [&]<unsigned op>() {
    constexpr bool literal = op >= 0xd0;
    constexpr bool inplace = op >= 0xb0 && !literal;
    constexpr auto base = literal ? (op < 0xd8 ? op - 0xd0 : op - 0xd8) + 0x90 : inplace ? op - 0x20 : op;
    const auto left = inplace ? insn->a : insn->b;
    const auto right = inplace ? insn->b : insn->c;
    if constexpr (base <= 0x9a) {
        const auto x = static_cast<std::int32_t>(GetFastCat1(regs, left));
        const auto y =
            static_cast<std::int32_t>(literal ? static_cast<std::uint32_t>(insn->extra) : GetFastCat1(regs, right));
        constexpr bool reverse = literal && base == 0x91;
        const auto result = IntegralBinop(reverse ? y : x, reverse ? x : y, base - 0x90);
        if (!result.has_value) return false;
        SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(result.value));
    } else if constexpr (base <= 0xa5) {
        const auto x = static_cast<std::int64_t>(GetFastWide(regs, left));
        const auto y = base >= 0xa3 ? static_cast<std::int32_t>(GetFastCat1(regs, right))
                                    : static_cast<std::int64_t>(GetFastWide(regs, right));
        const auto result = IntegralBinop(x, y, base - 0x9b);
        if (!result.has_value) return false;
        SetFastWide(regs, insn->a, static_cast<std::uint64_t>(result.value));
    } else if constexpr (base <= 0xaa) {
        const auto x = AsFloat(GetFastCat1(regs, left));
        const auto y = AsFloat(GetFastCat1(regs, right));
        SetFastCat1(regs, insn->a, FloatBits(FloatingBinop(x, y, base - 0xa6).value));
    } else {
        const auto x = AsDouble(GetFastWide(regs, left));
        const auto y = AsDouble(GetFastWide(regs, right));
        SetFastWide(regs, insn->a, DoubleBits(FloatingBinop(x, y, base - 0xab).value));
    }
    return true;
};

const auto array_access = [&]<unsigned op>() {
    constexpr bool put = op >= 0x4b;
    constexpr auto kind = put ? op - 7 : op;
    const auto array = GetFastRef(regs, insn->b);
    if (!array.IsValid()) return false;
    const auto index = GetFastCat1(regs, insn->c);
    std::uint64_t bits{};
    if constexpr (put) {
        // Do not throw or normalize a null source before the bounds/kind checks.
        const auto& value = regs[insn->a];
        if constexpr (kind == 0x46) {
            if (value.bits || (value.tag != SlotTag::ref && value.tag != SlotTag::cat1)) return false;
        } else if constexpr (kind == 0x45) {
            if (value.tag != SlotTag::wide_lo || regs[insn->a + 1].tag != SlotTag::wide_hi) return false;
            bits = GetFastWide(regs, insn->a);
        } else {
            if (value.tag != SlotTag::cat1) return false;
            bits = value.bits;
        }
    }
    if (!model->TryArrayAccess(array, index, op, bits)) return false;
    if constexpr (put && kind == 0x46) regs[insn->a].tag = SlotTag::ref;
    if constexpr (!put) {
        if constexpr (kind == 0x45)
            SetFastWide(regs, insn->a, bits);
        else if constexpr (kind == 0x46)
            SetFastRef(regs, insn->a, VmObjectRef(static_cast<std::uint32_t>(bits)));
        else
            SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(bits));
    }
    return true;
};

const auto field_access = [&]<unsigned op>() {
    constexpr bool is_static = op >= 0x60;
    constexpr unsigned offset = op - (is_static ? 0x60 : 0x52);
    constexpr bool put = offset >= 7;
    constexpr bool wide = offset % 7 == 1;
    constexpr bool ref = offset % 7 == 2;
    const auto slot = insn->resolved_aux;
    if (slot == kInvalidFastIndex) return false;
    if constexpr (is_static) {
        auto& storage = insn->static_owner->static_storage;
        if constexpr (put) {
            if constexpr (wide) {
                const auto bits = GetFastWide(regs, insn->a);
                storage[slot] = static_cast<std::uint32_t>(bits);
                storage[slot + 1] = static_cast<std::uint32_t>(bits >> 32);
            } else
                storage[slot] = ref ? GetFastRef(regs, insn->a).Value() : GetFastCat1(regs, insn->a);
        } else if constexpr (wide)
            SetFastWide(regs, insn->a, storage[slot] | (static_cast<std::uint64_t>(storage[slot + 1]) << 32));
        else
            regs[insn->a] = {storage[slot], ref ? SlotTag::ref : SlotTag::cat1};
    } else {
        const auto receiver = GetFastRef(regs, insn->b);
        if (!receiver.IsValid()) return false;
        const auto slots = model->TryInstanceSlots(receiver);
        if (slot + (wide ? 2U : 1U) > slots.size()) return false;
        if constexpr (put) {
            if constexpr (wide)
                SetFastWide(slots.data(), slot, GetFastWide(regs, insn->a));
            else if constexpr (ref)
                SetFastRef(slots.data(), slot, GetFastRef(regs, insn->a));
            else
                SetFastCat1(slots.data(), slot, GetFastCat1(regs, insn->a));
        } else if constexpr (wide)
            SetFastWide(regs, insn->a, slots[slot].bits | (static_cast<std::uint64_t>(slots[slot + 1].bits) << 32));
        else
            regs[insn->a] = {slots[slot].bits, ref ? SlotTag::ref : SlotTag::cat1};
    }
    return true;
};
