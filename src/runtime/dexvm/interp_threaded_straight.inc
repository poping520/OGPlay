OGPLAY_OP(00) {
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(01) OGPLAY_OP(02) OGPLAY_OP(03) {
    SetFastCat1(regs, insn->a, GetFastCat1(regs, insn->b));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(04) OGPLAY_OP(05) OGPLAY_OP(06) {
    SetFastWide(regs, insn->a, GetFastWide(regs, insn->b));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(07) OGPLAY_OP(08) OGPLAY_OP(09) {
    SetFastRef(regs, insn->a, GetFastRef(regs, insn->b));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(0a) {
    if (frame_ptr->last_result.kind != VmValue::Kind::cat1) {
        FailCode("move-result without cat1 result");
    }

    SetFastCat1(regs, insn->a, frame_ptr->last_result.cat1);
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(0b) {
    if (frame_ptr->last_result.kind != VmValue::Kind::wide) {
        FailCode("move-result-wide without wide result");
    }

    SetFastWide(regs, insn->a, frame_ptr->last_result.wide);
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(0c) {
    if (frame_ptr->last_result.kind != VmValue::Kind::ref) {
        FailCode("move-result-object without reference result");
    }

    SetFastRef(regs, insn->a, frame_ptr->last_result.ref);
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(0d) {
    if (!frame_ptr->caught.IsValid()) {
        FailCode("move-exception without caught exception");
    }

    SetFastRef(regs, insn->a, frame_ptr->caught);
    frame_ptr->caught = VmObjectRef{};
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(0e) OGPLAY_OP(0f) OGPLAY_OP(10) OGPLAY_OP(11) {
    VmValue result;
    if (insn->opcode == 0x0f) {
        result = VmValue::Int(static_cast<std::int32_t>(GetFastCat1(regs, insn->a)));
    } else if (insn->opcode == 0x10) {
        result = VmValue::Long(static_cast<std::int64_t>(GetFastWide(regs, insn->a)));
    } else if (insn->opcode == 0x11) {
        result = VmValue::Ref(GetFastRef(regs, insn->a));
    }
    exit_result = result;
    OGPLAY_RECORD_TRACE(DexVmTraceKind::method_exit, execution, frame_ptr->method, insn->dex_pc, insn->opcode);
    if (frame_ptr->synchronized_monitor.IsValid()) ReleaseFrameMonitor(*frame_ptr);
    frames.pop_back();
    if (!frames.empty()) {
        auto& caller = frames.back();
        caller.last_result = result;
        caller.pc += caller.pending_advance;
        caller.pending_advance = 0;
    }
    goto reload;
}

OGPLAY_OP(12) OGPLAY_OP(13) OGPLAY_OP(14) {
    SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(insn->extra));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(15) {
    SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(insn->extra) << 16U);
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(16) OGPLAY_OP(17) {
    SetFastWide(regs, insn->a,
                static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(insn->extra))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(18) {
    SetFastWide(regs, insn->a, insn->extra);
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(19) {
    SetFastWide(regs, insn->a, insn->extra << 48U);
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(1a) OGPLAY_OP(1b) {
    const auto index = static_cast<std::uint32_t>(insn->extra);
    PrepareSafeAllocation(JavaObjectModel::EstimateStringBytes(linker->Image(dex_unit).strings[index].value.size()),
                          insn->opcode == 0x1a ? "const-string" : "const-string-jumbo");
    SetFastRef(regs, insn->a, InternDexString(dex_unit, index));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(1c) {
    SetFastRef(regs, insn->a,
               model->ClassObject(linker->ResolveTypeIndex(dex_unit, static_cast<std::uint32_t>(insn->extra),
                                                           frame_ptr->method->owner)));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(28) OGPLAY_OP(29) OGPLAY_OP(2a) {
    OGPLAY_DISPATCH_TO(insn->branch_target);
}

OGPLAY_OP(2d) {
    const auto lhs = AsFloat(GetFastCat1(regs, insn->b));
    const auto rhs = AsFloat(GetFastCat1(regs, insn->c));
    const auto result = lhs > rhs ? 1 : (lhs == rhs ? 0 : -1);
    SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(result));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(2e) {
    const auto lhs = AsFloat(GetFastCat1(regs, insn->b));
    const auto rhs = AsFloat(GetFastCat1(regs, insn->c));
    const auto result = lhs < rhs ? -1 : (lhs == rhs ? 0 : 1);
    SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(result));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(2f) {
    const auto lhs = AsDouble(GetFastWide(regs, insn->b));
    const auto rhs = AsDouble(GetFastWide(regs, insn->c));
    const auto result = lhs > rhs ? 1 : (lhs == rhs ? 0 : -1);
    SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(result));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(30) {
    const auto lhs = AsDouble(GetFastWide(regs, insn->b));
    const auto rhs = AsDouble(GetFastWide(regs, insn->c));
    const auto result = lhs < rhs ? -1 : (lhs == rhs ? 0 : 1);
    SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(result));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(31) {
    const auto lhs = static_cast<std::int64_t>(GetFastWide(regs, insn->b));
    const auto rhs = static_cast<std::int64_t>(GetFastWide(regs, insn->c));
    const auto result = lhs > rhs ? 1 : (lhs == rhs ? 0 : -1);
    SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(result));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(32) {
    const bool refs = regs[insn->a].tag == SlotTag::ref || regs[insn->b].tag == SlotTag::ref;
    const auto lhs = refs ? GetFastRef(regs, insn->a).Value() : GetFastCat1(regs, insn->a);
    const auto rhs = refs ? GetFastRef(regs, insn->b).Value() : GetFastCat1(regs, insn->b);
    OGPLAY_DISPATCH_TO(lhs == rhs ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(33) {
    const bool refs = regs[insn->a].tag == SlotTag::ref || regs[insn->b].tag == SlotTag::ref;
    const auto lhs = refs ? GetFastRef(regs, insn->a).Value() : GetFastCat1(regs, insn->a);
    const auto rhs = refs ? GetFastRef(regs, insn->b).Value() : GetFastCat1(regs, insn->b);
    OGPLAY_DISPATCH_TO(lhs != rhs ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(34) {
    if (regs[insn->a].tag == SlotTag::ref || regs[insn->b].tag == SlotTag::ref)
        FailCode("reference compared with ordered if");
    const auto lhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->a));
    const auto rhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->b));
    OGPLAY_DISPATCH_TO(lhs < rhs ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(35) {
    if (regs[insn->a].tag == SlotTag::ref || regs[insn->b].tag == SlotTag::ref)
        FailCode("reference compared with ordered if");
    const auto lhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->a));
    const auto rhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->b));
    OGPLAY_DISPATCH_TO(lhs >= rhs ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(36) {
    if (regs[insn->a].tag == SlotTag::ref || regs[insn->b].tag == SlotTag::ref)
        FailCode("reference compared with ordered if");
    const auto lhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->a));
    const auto rhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->b));
    OGPLAY_DISPATCH_TO(lhs > rhs ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(37) {
    if (regs[insn->a].tag == SlotTag::ref || regs[insn->b].tag == SlotTag::ref)
        FailCode("reference compared with ordered if");
    const auto lhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->a));
    const auto rhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->b));
    OGPLAY_DISPATCH_TO(lhs <= rhs ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(38) {
    const auto& slot = regs[insn->a];
    const auto lhs = slot.tag == SlotTag::ref ? slot.bits : GetFastCat1(regs, insn->a);
    OGPLAY_DISPATCH_TO(lhs == 0 ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(39) {
    const auto& slot = regs[insn->a];
    const auto lhs = slot.tag == SlotTag::ref ? slot.bits : GetFastCat1(regs, insn->a);
    OGPLAY_DISPATCH_TO(lhs != 0 ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(3a) {
    if (regs[insn->a].tag == SlotTag::ref) FailCode("reference compared with ordered ifz");
    const auto lhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->a));
    OGPLAY_DISPATCH_TO(lhs < 0 ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(3b) {
    if (regs[insn->a].tag == SlotTag::ref) FailCode("reference compared with ordered ifz");
    const auto lhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->a));
    OGPLAY_DISPATCH_TO(lhs >= 0 ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(3c) {
    if (regs[insn->a].tag == SlotTag::ref) FailCode("reference compared with ordered ifz");
    const auto lhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->a));
    OGPLAY_DISPATCH_TO(lhs > 0 ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(3d) {
    if (regs[insn->a].tag == SlotTag::ref) FailCode("reference compared with ordered ifz");
    const auto lhs = static_cast<std::int32_t>(GetFastCat1(regs, insn->a));
    OGPLAY_DISPATCH_TO(lhs <= 0 ? insn->branch_target : ip + 1U);
}

OGPLAY_OP(7b) {
    // neg-int
    SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(0U - GetFastCat1(regs, insn->b)));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(7c) {
    // not-int
    SetFastCat1(regs, insn->a, ~GetFastCat1(regs, insn->b));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(7d) {
    // neg-long
    SetFastWide(regs, insn->a, static_cast<std::uint64_t>(0U - GetFastWide(regs, insn->b)));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(7e) {
    // not-long
    SetFastWide(regs, insn->a, ~GetFastWide(regs, insn->b));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(7f) {
    // neg-float
    SetFastCat1(regs, insn->a, FloatBits(-AsFloat(GetFastCat1(regs, insn->b))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(80) {
    // neg-double
    SetFastWide(regs, insn->a, DoubleBits(-AsDouble(GetFastWide(regs, insn->b))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(81) {
    // int-to-long
    SetFastWide(
        regs, insn->a,
        static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(GetFastCat1(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(82) {
    // int-to-float
    SetFastCat1(regs, insn->a, FloatBits(static_cast<float>(static_cast<std::int32_t>(GetFastCat1(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(83) {
    // int-to-double
    SetFastWide(regs, insn->a, DoubleBits(static_cast<double>(static_cast<std::int32_t>(GetFastCat1(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(84) {
    // long-to-int
    SetFastCat1(regs, insn->a, static_cast<std::uint32_t>(GetFastWide(regs, insn->b)));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(85) {
    // long-to-float
    SetFastCat1(regs, insn->a, FloatBits(static_cast<float>(static_cast<std::int64_t>(GetFastWide(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(86) {
    // long-to-double
    SetFastWide(regs, insn->a, DoubleBits(static_cast<double>(static_cast<std::int64_t>(GetFastWide(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(87) {
    // float-to-int
    SetFastCat1(regs, insn->a,
                static_cast<std::uint32_t>(SaturateToInt<std::int32_t>(AsFloat(GetFastCat1(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(88) {
    // float-to-long
    SetFastWide(regs, insn->a,
                static_cast<std::uint64_t>(SaturateToInt<std::int64_t>(AsFloat(GetFastCat1(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(89) {
    // float-to-double
    SetFastWide(regs, insn->a, DoubleBits(static_cast<double>(AsFloat(GetFastCat1(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(8a) {
    // double-to-int
    SetFastCat1(regs, insn->a,
                static_cast<std::uint32_t>(SaturateToInt<std::int32_t>(AsDouble(GetFastWide(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(8b) {
    // double-to-long
    SetFastWide(regs, insn->a,
                static_cast<std::uint64_t>(SaturateToInt<std::int64_t>(AsDouble(GetFastWide(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(8c) {
    // double-to-float
    SetFastCat1(regs, insn->a, FloatBits(static_cast<float>(AsDouble(GetFastWide(regs, insn->b)))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(8d) {
    // int-to-byte
    SetFastCat1(regs, insn->a,
                static_cast<std::uint32_t>(
                    static_cast<std::int32_t>(static_cast<std::int8_t>(GetFastCat1(regs, insn->b) & 0xffU))));
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(8e) {
    // int-to-char
    SetFastCat1(regs, insn->a, GetFastCat1(regs, insn->b) & 0xffffU);
    OGPLAY_DISPATCH_NEXT();
}

OGPLAY_OP(8f) {
    // int-to-short
    SetFastCat1(regs, insn->a,
                static_cast<std::uint32_t>(
                    static_cast<std::int32_t>(static_cast<std::int16_t>(GetFastCat1(regs, insn->b) & 0xffffU))));
    OGPLAY_DISPATCH_NEXT();
}
