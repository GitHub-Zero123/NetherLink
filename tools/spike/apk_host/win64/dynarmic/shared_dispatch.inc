// Shared A64 terminal overlay for the pinned Dynarmic x64 backend.
// A branch site owns two private target hints. For RET, use the predicted
// return cell first and keep one site hint for repeated prediction misses.
void A64EmitX64::EmitSharedIndirect(IR::LocationDescriptor initial_location, bool is_single_step, bool returning) {
    EmitSharedLoopFlush();
    if (terminal_charge)
        EmitAddCycles(terminal_charge);

    const bool predict = returning && shared_link_resolver &&
                         conf.HasOptimization(OptimizationFlag::ReturnStackBuffer);
    const bool dispatch = conf.HasOptimization(OptimizationFlag::FastDispatch);
    if (is_single_step || (!predict && !dispatch)) {
        EmitSharedDispatch();
        return;
    }

    Xbyak::Label exit;
    // Only plain terminals can consume the SUB flags. Nested terminals
    // were charged before their enclosing condition and must reload.
    if (conf.enable_cycle_counting) {
        if (!terminal_charge)
            code.cmp(qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)], 0);
        code.jle(exit, code.T_NEAR);
    }
    code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);
    code.jne(exit, code.T_NEAR);

    // Build the full key once, even on a return prediction miss. R11
    // retains the unmasked PC for the slow exit and the lookup trampoline.
    code.mov(rdx, qword[r15 + offsetof(A64JitState, shared_observed_generation)]);
    EmitSharedPCValue(rax);
    code.and_(rax, code.Const(qword, A64::LocationDescriptor::pc_mask));
    constexpr auto shift = A64::LocationDescriptor::fpcr_shift;
    constexpr auto mask = A64::LocationDescriptor::fpcr_mask;
    if (shared_static_fpcr) {
        const auto flags = initial_location.Value() & (u64(mask) << shift);
        if (flags)
            code.or_(rax, code.Const(qword, flags));
    } else {
        code.mov(ecx, dword[r15 + offsetof(A64JitState, fpcr)]);
        code.and_(ecx, mask);
        code.shl(rcx, shift);
        code.or_(rax, rcx);
    }

    if (predict) {
        Xbyak::Label miss;
        code.mov(ecx, dword[r15 + offsetof(A64JitState, shared_rsb_ptr)]);
        code.dec(ecx);
        code.and_(ecx, u32(A64JitState::RSBPtrMask));
        code.mov(dword[r15 + offsetof(A64JitState, shared_rsb_ptr)], ecx);
        // A generation change may have retired the region containing the
        // cell itself. Never dereference it before validating both keys.
        code.cmp(qword[r15 + offsetof(A64JitState, shared_rsb_generations) + rcx * 8], rdx);
        code.jne(miss, code.T_SHORT);
        code.cmp(qword[r15 + offsetof(A64JitState, shared_rsb_locations) + rcx * 8], rax);
        code.jne(miss, code.T_SHORT);
        code.mov(rcx, qword[r15 + offsetof(A64JitState, shared_rsb_cells) + rcx * 8]);
        code.jmp(qword[rcx]);
        code.L(miss);
    }

    if (dispatch) {
        using Entry = A64JitState::SharedDispatchCacheEntry;
        const auto pc = initial_location.Value();
        const auto slot = ((pc >> 2) ^ (pc >> 12) ^ (pc >> 32)) & (A64JitState::SharedDispatchCacheSize / 2 - 1);
        const auto base = offsetof(A64JitState, shared_dispatch_cache) + slot * 2 * sizeof(Entry);
        for (unsigned way = 0; way < (predict ? 1u : 2u); ++way) {
            Xbyak::Label next;
            const auto entry = base + way * sizeof(Entry);
            code.cmp(qword[r15 + entry + offsetof(Entry, generation)], rdx);
            code.jne(next, code.T_SHORT);
            code.cmp(qword[r15 + entry + offsetof(Entry, location)], rax);
            code.jne(next, code.T_SHORT);
            code.jmp(qword[r15 + entry + offsetof(Entry, entrypoint)]);
            code.L(next);
        }
        // The permanent prelude expects RAX = descriptor, RBX = slot.
        // Tail-jump: a lookup may advance the reader epoch and free us.
        EmitSharedPCFlush();
        if (predict) {
            code.lea(rbx, ptr[r15 + base]);
        } else {
            code.mov(ecx, dword[r15 + base + offsetof(Entry, replacement)]);
            code.xor_(dword[r15 + base + offsetof(Entry, replacement)], u32(sizeof(Entry)));
            code.lea(rbx, ptr[r15 + base + rcx]);
        }
        code.jmp(qword[r15 + offsetof(A64JitState, shared_indirect_lookup)]);
    }
    code.L(exit);
    EmitSharedDispatch();
}
