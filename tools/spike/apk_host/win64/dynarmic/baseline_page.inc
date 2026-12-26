// All branches in the prefix are relative to the beginning of the slow
// path. Assemble once per width/layout instead of building a label map for
// every single guest memory operation. No guest or executable pointers.
struct PagePrefix {
    std::array<u8, 80> code{};
    std::size_t size{};
};
struct PageAssembler final : Xbyak::CodeGenerator {
    PageAssembler(PagePrefix& prefix, unsigned bytes, bool arena, bool load)
            : CodeGenerator(prefix.code.size(), prefix.code.data()) {
        Xbyak::Label slow;
        mov(rdx, rbx);
        shr(rdx, 12);
        cmp(rdx, 1 << 23);
        jae(slow, T_SHORT);
        if (arena) {
            constexpr int tagOffset = (1 << 23) + 65536;
            cmp(byte[r13 + rdx - tagOffset], 0);
            je(slow, T_SHORT);
        } else {
            mov(rdx, qword[r14 + rdx * 8]);
            test(rdx, rdx);
            jz(slow, T_SHORT);
        }
        if (bytes > 1) {
            mov(ecx, ebx);
            and_(ecx, 4095);
            cmp(ecx, 4096 - bytes);
            ja(slow, T_SHORT);
        }
        // Only fully RW guest pages are present. All other permissions, high
        // addresses and cross-page accesses retain the normal checked callbacks.
        const auto& base = arena ? r13 : rdx;
        if (load) {
            switch (bytes) {
            case 1: movzx(eax, byte[base + rbx]); break;
            case 2: movzx(eax, word[base + rbx]); break;
            case 4: mov(eax, dword[base + rbx]); break;
            case 8: mov(rax, qword[base + rbx]); break;
            default: throw std::logic_error("unexpected scalar load width");
            }
        } else {
            switch (bytes) {
            case 1: mov(byte[base + rbx], al); break;
            case 2: mov(word[base + rbx], ax); break;
            case 4: mov(dword[base + rbx], eax); break;
            case 8: mov(qword[base + rbx], rax); break;
            default: throw std::logic_error("unexpected scalar store width");
            }
        }
        // Reserve the jump over the per-site register spill and callback.
        jmp(slow, T_NEAR);
        L(slow);
        ready();
        prefix.size = getSize();
    }
};

// Included inside the pinned x64 baseline emitter. Its non-fastmem path spills
// the GPR/SIMD caches and calls the host even for a single stack load.
// RBX holds the guest address, RAX the scalar/result. With the sparse arena,
// R13 points to guest byte zero and R14 remains free to cache the guest SP.
// RCX/RDX are scratch at both sites; keep RBX intact for pair/writeback forms.
std::size_t TryPageAccess(unsigned bytes, bool load) {
    const bool arena = !config.page_table && config.fastmem_pointer && *config.fastmem_pointer &&
        !config.silently_mirror_fastmem && config.fastmem_address_space_bits == 35;
    if ((!arena && !config.page_table) || config.page_table_address_space_bits != 35 ||
        config.page_table_pointer_mask_bits || !config.absolute_offset_page_table ||
        config.silently_mirror_page_table || (config.fastmem_pointer && config.fastmem_address_space_bits != 35))
        return 0;
    static const auto prefixes = [] {
        std::array<PagePrefix, 16> table{};
        for (unsigned i = 0; i < table.size(); ++i)
            PageAssembler{table[i], 1u << (i % 4), bool(i & 4), bool(i & 8)};
        return table;
    }();
    if (!std::has_single_bit(bytes) || bytes > 8)
        throw std::logic_error("unexpected scalar access width");
    const auto& prefix = prefixes[std::countr_zero(bytes) + (arena ? 4 : 0) + (load ? 8 : 0)];
    const auto begin = getSize();
    setSize(begin + prefix.size);
    std::copy_n(prefix.code.data(), prefix.size, getCode<u8*>() + begin);
    return getSize();
}

// Called only for T_NEAR jumps in the fixed 512 KiB scratch buffer.
// The last four bytes encode the displacement relative to the next PC.
void PatchForwardJump(std::size_t resume) {
    rewrite(resume - 4, getSize() - resume, 4);
}
