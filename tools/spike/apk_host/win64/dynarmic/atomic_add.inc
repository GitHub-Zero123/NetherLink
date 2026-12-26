// At shared block entry the architectural GPRs are still materialized.
// The normal body remains the precise fallback, including memory faults.
#if A2E_DYNARMIC_SHARDED_MONITOR
if (shared_optimized && !ctx.IsSingleStep() && conf.global_monitor &&
    conf.fastmem_exclusive_access && conf.fastmem_pointer && *conf.fastmem_pointer &&
    conf.fastmem_address_space_bits == 35 && !conf.silently_mirror_fastmem &&
    !conf.page_table && !conf.very_verbose_debugging_output) {
    const auto guest = [&](unsigned index) {
        return qword[r15 + offsetof(A64JitState, reg) + index * sizeof(u64)];
    };
    const auto guardAddress = [&](unsigned address, bool wide, Xbyak::Label& fallback, int offset = 0) {
        // Same 35-bit arena and page tags as the private baseline emitter.
        // Natural alignment guarantees the operand fits in one page/granule.
        code.mov(r9, guest(address));
        if (offset) {
            code.test(r9, r9);
            code.jz(fallback, code.T_NEAR);
            code.add(r9, offset);
            code.jc(fallback, code.T_NEAR);
        }
        code.test(r9d, wide ? 7 : 3);
        code.jnz(fallback, code.T_NEAR);
        code.mov(rax, r9);
        code.shr(rax, 12);
        code.cmp(rax, 1 << 23);
        code.jae(fallback, code.T_NEAR);
        constexpr int tagOffset = (1 << 23) + 65536;
        code.cmp(byte[r13 + rax - tagOffset], 1);
        code.jne(fallback, code.T_NEAR);

    };
    // Use the same monitor as the generic exclusive paths. Advancing
    // the epoch also invalidates other lanes' same-value reservations.
    const auto commitExclusive = [&] {
        EmitExclusiveBumpEpoch(code, conf, r8);
        code.mov(rdx, qword[r15 + offsetof(A64JitState, runtime_exclusive_reservation)]);
        code.mov(qword[rdx + offsetof(ExclusiveMonitor::Reservation, epoch)], 0);
        code.mov(byte[r15 + offsetof(A64JitState, exclusive_state)], 0);
    };
    if (ctx.Location().PC() == nldyn::weakLockPc && block.CycleCount() == 1 &&
        !words.empty() && words[0] == 0xd4000001u) {
        // A dedicated SVC slot, bound only for the audited libc++ import.
        // An expired weak reference needs an acquire load but no write.
        Xbyak::Label fallback, mismatch, expired, done;
        code.mov(rcx, qword[r15 + offsetof(A64JitState, runtime_tpidr_el0)]);
        code.test(rcx, rcx);
        code.jz(fallback, code.T_NEAR);
        code.cmp(byte[rcx + offsetof(nldyn::LaneTls, weakLock)], 0);
        code.je(fallback, code.T_NEAR);
        guardAddress(0, true, fallback, 8);
        code.mov(rax, qword[r13 + r9]);
        code.cmp(rax, -1);
        code.je(expired, code.T_NEAR);
        code.mov(rcx, rax);
        code.inc(rcx);
        code.js(fallback, code.T_NEAR); // malformed negative count or overflow
        EmitExclusiveLock(code, conf, r9, r8, edx);
        code.lock();
        code.cmpxchg(qword[r13 + r9], rcx);
        code.jne(mismatch, code.T_NEAR);
        commitExclusive();
        EmitExclusiveUnlock(code, r8, edx);
        code.jmp(done, code.T_NEAR); // X0 already holds the control block
        code.L(expired);
        code.mov(guest(0), 0);
        code.mov(byte[r15 + offsetof(A64JitState, exclusive_state)], 0);
        code.L(done);
        if (conf.enable_cycle_counting) EmitAddCycles(1);
        EmitSharedLink(ctx.Location().AdvancePC(4), ctx.Location(), false, SharedLinkState::EagerGuard);
        code.L(mismatch);
        EmitExclusiveUnlock(code, r8, edx);
        code.L(fallback);
    } else if (const auto op = nldyn::AtomicAdd::match(words, block.CycleCount())) {
        Xbyak::Label fallback;
        guardAddress(op->address, op->wide, fallback);
        EmitExclusiveLock(code, conf, r9, r8, edx);
        commitExclusive();
        code.mov(rax, guest(op->saveAddend ? op->oldValue : op->addend));
        if (!op->wide) code.mov(eax, eax);
        if (op->saveAddend) code.mov(guest(op->addend), rax);
        code.mov(rcx, rax);
        code.lock();
        if (op->wide) code.xadd(qword[r13 + r9], rcx);
        else code.xadd(dword[r13 + r9], ecx);
        EmitExclusiveUnlock(code, r8, edx);
        code.mov(guest(op->oldValue), rcx);
        if (op->wide) code.add(rax, rcx);
        else code.add(eax, ecx);
        code.mov(guest(op->sum), rax);
        code.mov(guest(op->status), 0);
        if (conf.enable_cycle_counting) EmitAddCycles(block.CycleCount());
        EmitSharedLink(ctx.Location().AdvancePC(int(block.CycleCount() * 4)), ctx.Location(),
                       false, SharedLinkState::EagerGuard);
        code.L(fallback);
    } else if (const auto cas = nldyn::AtomicCas::match(words, block.CycleCount())) {
        Xbyak::Label fallback, mismatch;
        const auto cycles = block.CycleCount() + 2;
        // A short slice must still be able to stop immediately after B.NE.
        if (conf.enable_cycle_counting) {
            code.cmp(qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)], int(cycles));
            code.jl(fallback, code.T_NEAR);
        }
        guardAddress(cas->address, cas->wide, fallback);
        code.mov(rax, guest(cas->saveExpected ? cas->observed : cas->expected));
        code.mov(rcx, guest(cas->desired));
        EmitExclusiveLock(code, conf, r9, r8, edx);
        code.lock();
        if (cas->wide) code.cmpxchg(qword[r13 + r9], rcx);
        else code.cmpxchg(dword[r13 + r9], ecx);
        code.jne(mismatch, code.T_NEAR);
        commitExclusive();
        EmitExclusiveUnlock(code, r8, edx);

        // On success the observed word equals the expected value. CMP set
        // Z and C, and CBNZ does not change NZCV.
        if (!cas->wide) code.mov(eax, eax);
        code.mov(guest(cas->observed), rax);
        if (cas->saveExpected) code.mov(guest(cas->expected), rax);
        code.mov(guest(cas->status), 0);
        code.mov(dword[r15 + offsetof(A64JitState, cpsr_nzcv)], NZCV::ToX64(0x60000000u));
        if (conf.enable_cycle_counting) EmitAddCycles(cycles);
        EmitSharedLink(ctx.Location().AdvancePC(int(cycles * 4)), ctx.Location(),
                       false, SharedLinkState::EagerGuard);
        // No architectural state was changed on a miss. The original load
        // and compare must establish the guest's reservation and exact flags.
        code.L(mismatch);
        EmitExclusiveUnlock(code, r8, edx);
        code.L(fallback);
    }
}
#endif
