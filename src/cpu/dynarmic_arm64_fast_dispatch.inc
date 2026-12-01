        // Included by the checked A32 ARM64 address-space overlay, at the start of
        // the dispatcher lookup after halt/tick checks. A hit branches straight to
        // the block, leaving live guest FPSR untouched; a miss falls through to
        // the C++ lookup, which refills the entry. Index must match FastDispatchIndex.
        oaknut::Label fast_dispatch_miss;
        static_assert(offsetof(A32JitState, regs) + 16 * sizeof(u32) == offsetof(A32JitState, upper_location_descriptor));
        code.LDUR(X0, Xstate, offsetof(A32JitState, regs) + 15 * sizeof(u32));
        code.LSR(X2, X0, 2);
        code.EOR(X2, X2, X0, oaknut::LogShift::LSR, 18);
        code.EOR(X2, X2, X0, oaknut::LogShift::LSR, 32);
        code.AND(X2, X2, kFastDispatchSize - 1);
        code.MOV(X1, mcl::bit_cast<u64>(fast_dispatch.data()));
        code.ADD(X1, X1, X2, oaknut::AddSubShift::LSL, 4);
        code.LDP(Xscratch0, Xscratch1, X1);
        code.CMP(X0, Xscratch0);
        code.B(oaknut::Cond::NE, fast_dispatch_miss);
        code.CBZ(Xscratch1, fast_dispatch_miss);
        code.BR(Xscratch1);
        code.l(fast_dispatch_miss);
