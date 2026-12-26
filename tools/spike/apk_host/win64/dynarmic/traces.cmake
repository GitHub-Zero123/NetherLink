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
foreach(unit IN ITEMS a64_emit_x64 emit_x64_memory a64_shared_code_cache)
    set(src "${x64_path}/${unit}.h")
    set(input "${DYNARMIC_DIR}/src/${src}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
    file(READ "${input}" code)
    if(unit STREQUAL "a64_shared_code_cache")
        nl_hook("struct SharedCodeSnapshot {" [=[struct SharedCodeSnapshot {
    std::uint64_t preferred_pc = 0;]=])
        nl_hook("static bool Request(SharedCodeCache&, SharedCodeSnapshot);"
                "static bool Request(SharedCodeCache&, SharedCodeSnapshot, bool precompile = false);")
        nl_hook("struct SharedCodeCacheAccess {" [=[struct SharedCodeCacheAccess {
    static constexpr std::size_t precompile_limit = 512;
    static std::uint64_t GuidedCount(SharedCodeCache&);]=])
    elseif(unit STREQUAL "a64_emit_x64")
        nl_hook("BlockDescriptor Emit(IR::Block& block);"
                "BlockDescriptor Emit(IR::Block& block, std::span<const std::optional<u32>> words = {});")
        nl_hook([=[    void EmitSharedReturn(IR::LocationDescriptor initial_location, bool is_single_step);
    void EmitSharedIndirect(IR::LocationDescriptor initial_location, bool is_single_step);]=]
                "    void EmitSharedIndirect(IR::LocationDescriptor initial_location, bool is_single_step, bool returning = false);")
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

set(cas_header "${CMAKE_CURRENT_LIST_DIR}/atomic_cas.hpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${cas_header}")
get_target_property(sources dynarmic SOURCES)
foreach(src IN ITEMS frontend/A64/translate/a64_translate frontend/A64/translate/impl/a64_exception_generating
                     backend/x64/a64_shared_code_cache backend/x64/a64_emit_x64 backend/x64/block_of_code)
    get_filename_component(unit "${src}" NAME)
    set(input "${DYNARMIC_DIR}/src/dynarmic/${src}.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
    file(READ "${input}" code)
    if(unit STREQUAL "a64_translate")
        # Only the worker knows the preference. It can exchange the two
        # existing forward edges; it cannot provide a new branch target.
        nl_hook("IR::Block TranslateTrace(LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code,
                         TranslationOptions options, bool constant_branches, bool conditional_fallthrough) {" [=[
IR::Block TranslateGuidedTrace(LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code,
                              TranslationOptions options, bool constant_branches, bool conditional_fallthrough,
                              u64 preferred_pc, bool& steered) {
    steered = false;]=])
        nl_hook("            const auto continuation = current.AdvancePC(4);" "            auto continuation = current.AdvancePC(4);")
        nl_hook("                const bool exit_on_true = no->next == continuation;
                const auto exit = LocationDescriptor{exit_on_true ? yes->next : no->next};" [=[
                bool exit_on_true = no->next == continuation;
                auto exit = LocationDescriptor{exit_on_true ? yes->next : no->next};
                const bool flip = preferred_pc && preferred_pc == pc && exit.PC() > pc &&
                    exit != continuation && !seen(exit.PC()) && memory_read_code(exit.PC());
                if (flip) {
                    std::swap(exit, continuation);
                    exit_on_true = !exit_on_true;
                }]=])
        nl_hook("                        next = continuation;" "                        steered |= flip;\n                        next = continuation;")
        nl_hook("            return TranslateTrace(descriptor, std::move(memory_read_code), options, constant_branches, false);"
                "            return TranslateGuidedTrace(descriptor, std::move(memory_read_code), options, constant_branches, false, 0, steered);")
        nl_hook("bool TranslateSingleInstruction(IR::Block& block," [=[
IR::Block TranslateTrace(LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code,
                         TranslationOptions options, bool constant_branches, bool conditional_fallthrough) {
    bool ignored;
    return TranslateGuidedTrace(descriptor, std::move(memory_read_code), options, constant_branches,
                                conditional_fallthrough, 0, ignored);
}

bool TranslateSingleInstruction(IR::Block& block,]=])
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
        # Before the first Run there is no foreground translation competing
        # for the worker. Use a bounded bulk queue without dropping jobs
        # just because the publisher briefly owns the cache mutex.
        nl_hook([=[bool SharedCodeCacheAccess::Request(SharedCodeCache& cache, SharedCodeSnapshot job) {
    auto& self = *cache.impl;
    std::unique_lock lock(self.mutex, std::try_to_lock);
    if (!lock.owns_lock() || self.stopping)]=] [=[bool SharedCodeCacheAccess::Request(SharedCodeCache& cache, SharedCodeSnapshot job, bool precompile) {
    auto& self = *cache.impl;
    std::unique_lock lock(self.mutex, std::defer_lock);
    if (precompile) lock.lock();
    else if (!lock.try_lock()) return false;
    if (self.stopping)]=])
        nl_hook("std::min(self.config.max_pending_jobs, self.config.worker_count * std::size_t{32})"
                "std::min(self.config.max_pending_jobs, precompile ? precompile_limit : self.config.worker_count * std::size_t{32})")
        nl_hook("namespace Dynarmic::A64 {\nusing namespace Backend::X64;" [=[namespace Dynarmic::A64 {
using namespace Backend::X64;
IR::Block TranslateGuidedTrace(LocationDescriptor, MemoryReadCodeFuncType, TranslationOptions,
                               bool, bool, u64, bool&);]=])
        nl_hook("SharedRegion& region, const SharedCodeSnapshot& job) {" "SharedRegion& region, const SharedCodeSnapshot& job, bool& steered) {")
        nl_hook("IR::Block ir = TranslateTrace(location, get_code," "IR::Block ir = TranslateGuidedTrace(location, get_code,")
        nl_hook("bool retry = false;" "bool retry = false;\n            bool steered = false;")
        nl_hook("Compile(*region, job);" "Compile(*region, job, publication.steered);")
        nl_hook("++statistics.compiled_blocks;" "++statistics.compiled_blocks;\n                            if (publication.steered) ++guided_count;")
        nl_hook("    SharedCodeCacheStatistics statistics;" "    SharedCodeCacheStatistics statistics;\n    u64 guided_count{};")
        nl_hook("void SharedCodeCache::RestorePersistence()" [=[
u64 SharedCodeCacheAccess::GuidedCount(SharedCodeCache& cache) {
    std::lock_guard lock(cache.impl->mutex);
    return cache.impl->guided_count;
}

void SharedCodeCache::RestorePersistence()]=])
        nl_hook("#include <algorithm>" "#include <algorithm>\n#include \"${cas_header}\"")
        # CAS crosses the conditional exit. Register its two additional words
        # for both page invalidation and persistent-cache source validation.
        nl_hook("const auto block = region.emitter.Emit(ir);" [=[
            if (nldyn::AtomicCas::match(job.instructions, ir.CycleCount())) {
                get_code(first_pc + ir.CycleCount() * 4);
                get_code(first_pc + (ir.CycleCount() + 1) * 4);
            }
            const auto block = region.emitter.Emit(ir, job.instructions);]=])
        nl_hook("conf.HasOptimization(OptimizationFlag::GetSetElimination) && !conf.enable_cycle_counting);"
                "conf.HasOptimization(OptimizationFlag::GetSetElimination), job.preferred_pc, steered);")
    else()
        set(query_header "${CMAKE_CURRENT_LIST_DIR}/thread_queries.hpp")
        set(query_body "${CMAKE_CURRENT_LIST_DIR}/thread_queries.inc")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${query_header}" "${query_body}")
        file(READ "${query_body}" queries)
        nl_hook("    GetUserCallback<&A64::UserCallbacks::CallSVC>().EmitCall"
                "${queries}\n    GetUserCallback<&A64::UserCallbacks::CallSVC>().EmitCall")
        nl_hook("    EmitReloadCachedRegisters();\n    // The kernel would"
                "    if (query) code.L(complete);\n    EmitReloadCachedRegisters();\n    // The kernel would")
        set(atomic_add "${CMAKE_CURRENT_LIST_DIR}/atomic_add.inc")
        set(atomic_header "${CMAKE_CURRENT_LIST_DIR}/atomic_add.hpp")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${atomic_add}" "${atomic_header}")
        file(READ "${atomic_add}" atomic_body)
        nl_hook("#include <algorithm>" "#include <algorithm>\n#include \"${atomic_header}\"\n#include \"${cas_header}\"\n#include \"${query_header}\"\n#include <mcl/bit_cast.hpp>\n#include \"dynarmic/backend/x64/exclusive_monitor_friend.h\"\n#include \"dynarmic/common/spin_lock_x64.h\"\n#include \"dynarmic/interface/exclusive_monitor.h\"")
        nl_hook("A64EmitX64::BlockDescriptor A64EmitX64::Emit(IR::Block& block) {" [=[
#if A2E_DYNARMIC_SHARDED_MONITOR
namespace {
#include "dynarmic/backend/x64/emit_exclusive_helpers_sharded.inc"
}
#endif
A64EmitX64::BlockDescriptor A64EmitX64::Emit(IR::Block& block, std::span<const std::optional<u32>> words) {]=])
        nl_hook("    if (shared_optimized)\n        EmitSharedLoopEntry();"
                "${atomic_body}\n    if (shared_optimized)\n        EmitSharedLoopEntry();")
        # PrepareBaselineEmission has already committed the whole body.
        # Reserve it once instead of asking Xbyak to check each output byte.
        set(baseline_input "${DYNARMIC_DIR}/src/dynarmic/backend/x64/a64_baseline_emit.inc")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${baseline_input}")
        file(READ "${baseline_input}" baseline_emit)
        nl_hook("#include \"dynarmic/backend/x64/a64_baseline_emit.inc\"" "${baseline_emit}")
        nl_hook("code.db(block.code.data(), block.code.size());" [=[
    const auto begin = code.getSize();
    code.setSize(begin + block.code.size());
    std::copy(block.code.begin(), block.code.end(), code.getCode<u8*>() + begin);]=])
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
        const bool dynamic = boost::get<IR::Term::FastDispatchHint>(&terminal) ||
                             boost::get<IR::Term::PopRSBHint>(&terminal);
        terminal_charge = shared_optimized && (direct || dynamic || shared_branch_flags || shared_check_bit_producer)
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
        # Plain BR/BLR/RET share a single guard and descriptor builder.
        # Keep the replacement local to the generated x64 overlay.
        set(dispatch_body "${CMAKE_CURRENT_LIST_DIR}/shared_dispatch.inc")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${dispatch_body}")
        string(FIND "${code}" "void A64EmitX64::EmitSharedIndirect(" dispatch_start)
        string(FIND "${code}" "void A64EmitX64::RegisterFastmemPatch(" dispatch_end)
        if(dispatch_start LESS 0 OR dispatch_end LESS_EQUAL dispatch_start)
            message(FATAL_ERROR "Dynarmic indirect dispatch boundaries changed")
        endif()
        string(SUBSTRING "${code}" 0 ${dispatch_start} before_dispatch)
        string(SUBSTRING "${code}" ${dispatch_end} -1 after_dispatch)
        file(READ "${dispatch_body}" dispatch)
        set(code "${before_dispatch}${dispatch}\n${after_dispatch}")
        nl_hook("EmitSharedReturn(initial_location, is_single_step);"
                "EmitSharedIndirect(initial_location, is_single_step, true);")
        # A final register read feeding only SetPC can go straight into R11.
        nl_hook([=[    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();

    if (reg == A64::Reg::R29 && UseCachedFP())]=] [=[    const bool feeds_pc = shared_dynamic_pc_inst && inst->UseCount() == 1 &&
                          !shared_dynamic_pc_inst->GetArg(0).IsImmediate() &&
                          shared_dynamic_pc_inst->GetArg(0).GetInst() == inst;
    const auto result = feeds_pc ? ctx.reg_alloc.ScratchGpr(HostLoc::R11) : ctx.reg_alloc.ScratchGpr();

    if (reg == A64::Reg::R29 && UseCachedFP())]=])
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
            "${overlay}/${x64_path}/a64_emit_x64.h" "${overlay}/${x64_path}/emit_x64_memory.h"
            "${overlay}/${x64_path}/a64_shared_code_cache.h")
        if(src MATCHES "nl_a64_(emit_x64|shared_code_cache)[.]cpp$")
            set_property(SOURCE "${src}" TARGET_DIRECTORY dynarmic APPEND PROPERTY OBJECT_DEPENDS "${cas_header}")
        endif()
        if(src MATCHES "nl_a64_emit_x64[.]cpp$")
            set_property(SOURCE "${src}" TARGET_DIRECTORY dynarmic APPEND PROPERTY OBJECT_DEPENDS "${atomic_header}" "${query_header}")
        endif()
    endif()
endforeach()
