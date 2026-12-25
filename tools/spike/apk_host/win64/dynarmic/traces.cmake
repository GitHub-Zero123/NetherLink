# The pinned A64 compiler supports forward-branch guards only with cycle
# accounting disabled. The host needs instruction budgets for thread scheduling.
# Use one guard per trace and charge the prefix on its taken exit. The normal
# fallthrough still charges the full trace once. Keep upstream sources clean.
function(nl_hook needle replacement)
    string(FIND "${code}" "${needle}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Dynarmic trace hook missing in ${src}: ${needle}")
    endif()
    string(REPLACE "${needle}" "${replacement}" code "${code}")
    set(code "${code}" PARENT_SCOPE)
endfunction()

get_target_property(sources dynarmic SOURCES)
foreach(src IN ITEMS frontend/A64/translate/a64_translate backend/x64/a64_shared_code_cache backend/x64/a64_emit_x64)
    get_filename_component(unit "${src}" NAME)
    set(input "${DYNARMIC_DIR}/src/dynarmic/${src}.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
    file(READ "${input}" code)
    if(unit STREQUAL "a64_translate")
        # A64 has no A32-style predicated block. Its IR already has a slot for
        # the length of a failed condition; keep that metadata with the block.
        nl_hook("guard_count == 4" "guard_count == 1")
        nl_hook("++guard_count;" "block.ConditionFailedCycleCount() = block.CycleCount();\n                        ++guard_count;")
        # A feature probe often jumps over an instruction the translator
        # cannot decode (e.g. an optional LSE atomic). Reject just the merge,
        # not the whole frequently executed prefix.
        nl_hook("if (revisits(revisits, block.GetTerminal()))"
                "const auto end = block.GetTerminal();\n        if (boost::get<IR::Term::Interpret>(&end) || revisits(revisits, end))")
    elseif(unit STREQUAL "a64_shared_code_cache")
        nl_hook("conf.HasOptimization(OptimizationFlag::GetSetElimination) && !conf.enable_cycle_counting);"
                "conf.HasOptimization(OptimizationFlag::GetSetElimination));")
    else()
        # Let the upstream selector fuse CMP+B.cond and CBZ/TBZ. At the
        # terminal all SSA values are dead (loop-carried GPRs exclude RAX).
        # Account the block without clobbering the live x64 flags with SUB.
        nl_hook("if (!shared_optimized || conf.enable_cycle_counting || conf.very_verbose_debugging_output)"
                "if (!shared_optimized || conf.very_verbose_debugging_output)")
        nl_hook("        EmitAddCycles(block.CycleCount());" [=[
        if (shared_branch_flags || shared_check_bit_producer) {
            const auto budget = qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)];
            code.mov(rax, budget);
            code.lea(rax, ptr[rax - static_cast<s32>(block.CycleCount())]);
            code.mov(budget, rax);
        } else {
            EmitAddCycles(block.CycleCount());
        }]=])
        nl_hook("ASSERT(shared_optimized && !conf.enable_cycle_counting);"
                "ASSERT(shared_optimized);")
        nl_hook("this, exit, target, initial = ctx.Location(), single_step = ctx.IsSingleStep()"
                "this, exit, target, initial = ctx.Location(), single_step = ctx.IsSingleStep(), prefix = ctx.block.ConditionFailedCycleCount()")
        nl_hook("EmitSharedLink(target, initial, single_step, SharedLinkState::EagerGuard);"
                "if (conf.enable_cycle_counting) EmitAddCycles(prefix);\n        EmitSharedLink(target, initial, single_step, SharedLinkState::EagerGuard);")
    endif()
    set(output "${CMAKE_CURRENT_BINARY_DIR}/nl_${unit}.cpp")
    file(CONFIGURE OUTPUT "${output}" CONTENT "${code}" @ONLY)
    list(FILTER sources EXCLUDE REGEX "(^|/)${src}[.]cpp$")
    list(APPEND sources "${output}")
endforeach()
set_property(TARGET dynarmic PROPERTY SOURCES "${sources}")
