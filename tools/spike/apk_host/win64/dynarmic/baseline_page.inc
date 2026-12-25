// Included inside the pinned x64 baseline emitter. Its non-fastmem path spills
// the GPR/SIMD caches and calls the host even for a single stack load.
// RBX holds the guest address, RAX the scalar/result. With the sparse arena,
// R13 points to guest byte zero and R14 remains free to cache the guest SP.
// RCX/RDX are scratch at both sites; keep RBX intact for pair/writeback forms.
void TryPageAccess(unsigned bytes, bool load, Xbyak::Label& done) {
    const bool arena = !config.page_table && config.fastmem_pointer && *config.fastmem_pointer &&
        !config.silently_mirror_fastmem && config.fastmem_address_space_bits == 35;
    if ((!arena && !config.page_table) || config.page_table_address_space_bits != 35 ||
        config.page_table_pointer_mask_bits || !config.absolute_offset_page_table ||
        config.silently_mirror_page_table || (config.fastmem_pointer && config.fastmem_address_space_bits != 35))
        return;
    Xbyak::Label slow;
    mov(rdx, rbx);
    shr(rdx, 12);
    cmp(rdx, 1 << 23);
    jae(slow, T_NEAR);
    if (arena) {
        constexpr int tagOffset = (1 << 23) + 65536;
        cmp(byte[r13 + rdx - tagOffset], 0);
        je(slow, T_NEAR);
        mov(rdx, r13);
    } else {
        mov(rdx, qword[r14 + rdx * 8]);
        test(rdx, rdx);
        jz(slow, T_NEAR);
    }
    mov(ecx, ebx);
    and_(ecx, 4095);
    if (bytes > 1) {
        cmp(ecx, 4096 - bytes);
        ja(slow, T_NEAR);
    }
    // Only fully RW guest pages are present. All other permissions, high
    // addresses and cross-page accesses retain the normal checked callbacks.
    if (load) {
        switch (bytes) {
        case 1: movzx(eax, byte[rdx + rbx]); break;
        case 2: movzx(eax, word[rdx + rbx]); break;
        case 4: mov(eax, dword[rdx + rbx]); break;
        case 8: mov(rax, qword[rdx + rbx]); break;
        default: throw std::logic_error("unexpected scalar load width");
        }
    } else {
        switch (bytes) {
        case 1: mov(byte[rdx + rbx], al); break;
        case 2: mov(word[rdx + rbx], ax); break;
        case 4: mov(dword[rdx + rbx], eax); break;
        case 8: mov(qword[rdx + rbx], rax); break;
        default: throw std::logic_error("unexpected scalar store width");
        }
    }
    jmp(done, T_NEAR);
    L(slow);
}
