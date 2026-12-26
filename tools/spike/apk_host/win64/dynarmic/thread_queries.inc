// HostCall has already spilled volatile values. The guest PC is set by
// the original SVC translation; retain its exclusive-state and halt checks.
Xbyak::Label callback, complete;
const auto pc = ctx.Location().PC();
const bool query = shared_optimized && !ctx.IsSingleStep() && !imm && ctx.block.CycleCount() == 1 &&
                   pc >= nldyn::queryBase && (pc - nldyn::queryBase) % 8 == 0 &&
                   (pc - nldyn::queryBase) / 8 < nldyn::queryNames.size();
if (query) {
    const auto slot = (pc - nldyn::queryBase) / 8;
    code.mov(rcx, qword[r15 + offsetof(A64JitState, runtime_tpidr_el0)]);
    code.test(rcx, rcx);
    code.jz(callback, code.T_SHORT);
    code.mov(rcx, qword[rcx + offsetof(nldyn::LaneTls, active)]);
    code.test(rcx, rcx);
    code.jz(callback, code.T_SHORT);
    if (slot == 1) {
        code.mov(rax, qword[r15 + offsetof(A64JitState, reg)]);
        code.cmp(rax, static_cast<int>(std::tuple_size_v<decltype(nldyn::ThreadQueries::local)>));
        code.jae(callback, code.T_SHORT);
        code.mov(rax, qword[rcx + rax * 8 + offsetof(nldyn::ThreadQueries, local)]);
    } else {
        const auto field = slot == 3 ? offsetof(nldyn::ThreadQueries, error) : offsetof(nldyn::ThreadQueries, id);
        code.mov(rax, qword[rcx + field]);
    }
    code.mov(qword[r15 + offsetof(A64JitState, reg)], rax);
    code.jmp(complete, code.T_NEAR);
    code.L(callback);
}
