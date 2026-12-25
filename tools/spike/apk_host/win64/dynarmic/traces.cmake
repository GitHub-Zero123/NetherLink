# The pinned A64 compiler supports forward-branch guards only with cycle
# accounting disabled. The host needs instruction budgets for thread scheduling.
# Charge only the executed prefix at each forward guard. The normal
# fallthrough still charges the full trace once. Keep upstream sources clean.
function(nl_hook needle replacement)
    string(FIND "${code}" "${needle}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Dynarmic trace hook missing in ${src}: ${needle}")
    endif()
    string(REPLACE "${needle}" "${replacement}" code "${code}")
    set(code "${code}" PARENT_SCOPE)
endfunction()

# The emitter is private to the pinned backend. Overlay both headers on
# every translation unit which sees them, without editing the dependency.
set(overlay "${CMAKE_CURRENT_BINARY_DIR}/nl_headers")
set(x64_path "dynarmic/backend/x64")
foreach(unit IN ITEMS a64_emit_x64 emit_x64_memory)
    set(src "${x64_path}/${unit}.h")
    set(input "${DYNARMIC_DIR}/src/${src}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
    file(READ "${input}" code)
    if(unit STREQUAL "a64_emit_x64")
        nl_hook("u64 shared_block_origin = 0;" "u64 shared_block_origin = 0;\n    size_t terminal_charge = 0;")
    else()
        # Unsigned compare against the 35-bit upper bound retains the high
        # address fallback without allocating and shifting a second GPR.
        nl_hook("if (ctx.conf.fastmem_address_space_bits < 32) {" [=[
        if (ctx.conf.fastmem_address_space_bits == 35) {
            code.cmp(vaddr, code.Const(qword, u64{1} << 35));
            code.jae(abort, code.T_NEAR);
            require_abort_handling = true;
        } else if (ctx.conf.fastmem_address_space_bits < 32) {]=])
    endif()
    file(CONFIGURE OUTPUT "${overlay}/${src}" CONTENT "${code}" @ONLY)
endforeach()

get_target_property(sources dynarmic SOURCES)
foreach(src IN ITEMS frontend/A64/translate/a64_translate frontend/A64/translate/impl/a64_exception_generating
                     backend/x64/a64_shared_code_cache backend/x64/a64_emit_x64 backend/x64/block_of_code)
    get_filename_component(unit "${src}" NAME)
    set(input "${DYNARMIC_DIR}/src/dynarmic/${src}.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
    file(READ "${input}" code)
    if(unit STREQUAL "a64_translate")
        # A64 has no A32-style predicated block. Its IR already has a slot for
        # the length of a failed condition; keep that metadata with the block.
        # The pinned translator emits <=4 side-effecting guards per <=64
        # instruction trace. Store one byte per exit in encounter order.
        nl_hook("++guard_count;" [=[ASSERT(guard_count < 4 && block.CycleCount() <= 64);
                        block.ConditionFailedCycleCount() |= block.CycleCount() << (guard_count * 8);
                        ++guard_count;]=])
        # Permit a guarded path to cross an immediate B/BL. Retain the
        # snapshot, visit and guard limits; never guess an indirect target.
        nl_hook("guard_count && ((!branch && !condition) || guard_count == 4)"
                "guard_count && ((!branch && !condition && !direct) || guard_count == 4)")
        # A feature probe often jumps over an instruction the translator
        # cannot decode (e.g. an optional LSE atomic). Reject just the merge,
        # not the whole frequently executed prefix.
        nl_hook("if (revisits(revisits, block.GetTerminal()))"
                "const auto end = block.GetTerminal();\n        if (boost::get<IR::Term::Interpret>(&end) || revisits(revisits, end))")
    elseif(unit STREQUAL "a64_exception_generating")
        # This host's SVC #0 imports either halt at PC+4 or resume there;
        # a fast callback cannot redirect PC. Keep CheckHalt for slow calls,
        # errors and reschedules. No synthetic push/pop of the return stack.
        nl_hook("    ir.PushRSB(ir.current_location->AdvancePC(4));"
                "    if (imm16.ZeroExtend() != 0) ir.PushRSB(ir.current_location->AdvancePC(4));")
        nl_hook("    ir.SetTerm(IR::Term::CheckHalt{IR::Term::PopRSBHint{}});" [=[
    if (imm16.ZeroExtend() == 0)
        ir.SetTerm(IR::Term::CheckHalt{IR::Term::LinkBlock{ir.current_location->AdvancePC(4)}});
    else
        ir.SetTerm(IR::Term::CheckHalt{IR::Term::PopRSBHint{}});]=])
    elseif(unit STREQUAL "block_of_code")
        # Saving SP around the Win64 lookup calls exceeds a short
        # displacement in the return trampoline.
        nl_hook("jne(return_to_caller);" "jne(return_to_caller, T_NEAR);")
        nl_hook("jng(return_to_caller);" "jng(return_to_caller, T_NEAR);")
    elseif(unit STREQUAL "a64_shared_code_cache")
        nl_hook("conf.HasOptimization(OptimizationFlag::GetSetElimination) && !conf.enable_cycle_counting);"
                "conf.HasOptimization(OptimizationFlag::GetSetElimination));")
    else()
        # With guarded 35-bit fastmem we can also fold small constant offsets.
        # The base still passes the normal upper-bound check. An offset crossing
        # either end faults into the upstream full-address callback.
        set(address_input "${DYNARMIC_DIR}/src/dynarmic/backend/x64/a64_memory_address.inc")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${address_input}")
        file(READ "${address_input}" address_code)
        nl_hook("#include \"dynarmic/backend/x64/a64_memory_address.inc\"" "${address_code}")
        nl_hook("!conf.optimize_zero_base_fastmem || conf.fastmem_pointer != uintptr_t{0} ||"
                "!conf.fastmem_pointer || *conf.fastmem_pointer == 0 || conf.silently_mirror_fastmem ||")
        nl_hook("conf.fastmem_address_space_bits != 64 || conf.page_table ||"
                "conf.fastmem_address_space_bits != 35 || conf.page_table ||")
        nl_hook("|| displacement == 0)" "|| displacement == 0 || displacement < -32768 || displacement > 32767)")
        # The ordinary branch need only inspect the final flag writer, not
        # require a single writer for the entire trace as loop retention does.
        nl_hook([=[    return false;
}

void A64EmitX64::PrepareSharedBranch]=] [=[    return !guard && after_producer;
}

void A64EmitX64::PrepareSharedBranch]=])
        nl_hook("    shared_branch_flags = SharedLoopNativeFlags(block);" "")
        nl_hook("    if (!branch || !direct(branch->then_) || !direct(branch->else_) || block.empty())" [=[
    if (const auto* cond = boost::get<IR::Term::If>(&terminal);
        cond && direct(cond->then_) && direct(cond->else_))
        shared_branch_flags = SharedNativeFlagsBeforeGuard(block, nullptr);
    if (!branch || !direct(branch->then_) || !direct(branch->else_) || block.empty())]=])
        # Consume native flags before charging the chosen direct edge.
        # The SUB then supplies the budget check without a second load.
        nl_hook("if (!shared_optimized || conf.enable_cycle_counting || conf.very_verbose_debugging_output)"
                "if (!shared_optimized || conf.very_verbose_debugging_output)")
        nl_hook("        EmitAddCycles(block.CycleCount());" [=[
        const auto terminal = block.GetTerminal();
        const bool direct = boost::get<IR::Term::LinkBlock>(&terminal) ||
                            boost::get<IR::Term::LinkBlockFast>(&terminal);
        terminal_charge = shared_optimized && (direct || shared_branch_flags || shared_check_bit_producer)
            ? block.CycleCount() : 0;
        if (!terminal_charge)
            EmitAddCycles(block.CycleCount());]=])
        nl_hook([=[    if (!is_single_step && (self_edge || cell)) {]=] [=[
    const bool charged = state == SharedLinkState::EagerGuard || terminal_charge != 0;
    if (state == SharedLinkState::Terminal && terminal_charge)
        EmitAddCycles(terminal_charge);
    if (!is_single_step && (self_edge || cell)) {]=])
        nl_hook([=[        code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);
        code.jne(fallback, code.T_NEAR);
        if (conf.enable_cycle_counting) {
            code.cmp(qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)], 0);
            code.jle(fallback, code.T_NEAR);
        }
        if (self_edge) {]=] [=[        if (conf.enable_cycle_counting) {
            if (!charged)
                code.cmp(qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)], 0);
            code.jle(fallback, code.T_SHORT);
        }
        code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);
        code.jne(fallback, code.T_SHORT);
        if (self_edge) {]=])
        nl_hook("ASSERT(shared_optimized && !conf.enable_cycle_counting);"
                [=[ASSERT(shared_optimized);
    // Consume one entry even if an immediate guard emits no branch.
    const size_t prefix = ctx.block.ConditionFailedCycleCount() & 0xff;
    ctx.block.ConditionFailedCycleCount() >>= 8;]=])
        nl_hook("this, exit, target, initial = ctx.Location(), single_step = ctx.IsSingleStep()"
                "this, exit, target, initial = ctx.Location(), single_step = ctx.IsSingleStep(), prefix")
        nl_hook("EmitSharedLink(target, initial, single_step, SharedLinkState::EagerGuard);"
                "if (conf.enable_cycle_counting) EmitAddCycles(prefix);\n        EmitSharedLink(target, initial, single_step, SharedLinkState::EagerGuard);")
    endif()
    set(output "${CMAKE_CURRENT_BINARY_DIR}/nl_${unit}.cpp")
    file(CONFIGURE OUTPUT "${output}" CONTENT "${code}" @ONLY)
    list(FILTER sources EXCLUDE REGEX "(^|/)${src}[.]cpp$")
    list(APPEND sources "${output}")
endforeach()
set_property(TARGET dynarmic PROPERTY SOURCES "${sources}")
get_target_property(dyn_source_dir dynarmic SOURCE_DIR)
foreach(src IN LISTS sources)
    if(src MATCHES "(^|/)(nl_)?a64_(interface|shared_code_cache|emit_x64|emit_x64_memory)[.]cpp$")
        get_filename_component(src "${src}" ABSOLUTE BASE_DIR "${dyn_source_dir}")
        set_property(SOURCE "${src}" TARGET_DIRECTORY dynarmic APPEND PROPERTY INCLUDE_DIRECTORIES "${overlay}")
        set_property(SOURCE "${src}" TARGET_DIRECTORY dynarmic APPEND PROPERTY OBJECT_DEPENDS
            "${overlay}/${x64_path}/a64_emit_x64.h" "${overlay}/${x64_path}/emit_x64_memory.h")
    endif()
endforeach()
