"""Small ELF64 loader for Android arm64-v8a libraries with ordinary RELA sections."""

import io
import struct

from elftools.elf.elffile import ELFFile

from .arm64 import UC_PROT_EXEC, UC_PROT_READ, UC_PROT_WRITE

PAGE = 4096
MAX_IMAGE = 512 << 20
MASK = (1 << 64) - 1


class Library:
    def __init__(self, apk, name, base):
        entry = apk.getinfo("lib/arm64-v8a/" + name)
        if entry.file_size > MAX_IMAGE:
            raise ValueError(f"{name}: oversized library")
        self.name = name
        self.base = base
        data = apk.read(entry)
        if not data.startswith(b"\x7fELF"):
            raise ValueError(f"{name}: not ELF")
        elf = self.elf = ELFFile(io.BytesIO(data))
        if (elf["e_machine"], elf["e_type"], elf.elfclass, elf.little_endian) != (
            "EM_AARCH64",
            "ET_DYN",
            64,
            True,
        ):
            raise ValueError(f"{name}: expected little-endian AArch64 DSO")
        dynamic = elf.get_section_by_name(".dynamic")
        if dynamic is None or not elf.get_section_by_name(".dynsym"):
            raise ValueError(f"{name}: missing dynamic sections")
        self.needed = [tag.needed for tag in dynamic.iter_tags("DT_NEEDED")]
        self.segments = list(elf.iter_segments("PT_LOAD"))
        self.size = max(s["p_vaddr"] + s["p_memsz"] for s in self.segments)
        if self.size > MAX_IMAGE:
            raise ValueError(f"{name}: oversized image")
        self.exports = {}
        self.symbols = []
        strings = elf.get_section_by_name(".dynstr").data()
        # Avoid constructing a Python ELF object per symbol / relocation on large engines.
        for off, info, _, section, value, _ in struct.iter_unpack(
            "<IBBHQQ", elf.get_section_by_name(".dynsym").data()
        ):
            symbol = strings[off : strings.index(b"\0", off)].decode()
            address = (value if section == 0xFFF1 else base + value) if section else 0
            if section and info >> 4 and symbol:
                self.exports[symbol] = address
            self.symbols.append((symbol, address, info >> 4 == 2))
        self.relocations = 0
        self.constructors = []

    def link(self, host, exports):
        image = bytearray(self.size)
        for s in self.segments:
            start = s["p_vaddr"]
            if s["p_filesz"] > s["p_memsz"]:
                raise ValueError(f"{self.name}: invalid LOAD size")
            # Copy in chunks: a single engine segment can be hundreds of MiB.
            stream = self.elf.stream
            stream.seek(s["p_offset"])
            for pos in range(0, s["p_filesz"], 1 << 22):
                size = min(1 << 22, s["p_filesz"] - pos)
                target = memoryview(image)[start + pos : start + pos + size]
                if stream.readinto(target) != size:
                    raise ValueError(f"{self.name}: truncated LOAD segment")
        for sec in self.elf.iter_sections():
            if sec.name.startswith((".relr.", ".android.rel", ".rel.")):
                raise ValueError(f"{self.name}: unsupported {sec.name}")
            if sec.name not in (".rela.dyn", ".rela.plt"):
                continue
            if sec["sh_type"] != "SHT_RELA" or sec["sh_entsize"] != 24:
                raise ValueError(f"{self.name}: expected unpacked ELF64 RELA in {sec.name}")
            for offset, info, addend in struct.iter_unpack("<QQq", sec.data()):
                kind = info & 0xFFFFFFFF
                if kind == 1027:  # R_AARCH64_RELATIVE
                    value = self.base
                elif kind in (257, 1025, 1026):  # ABS64, GLOB_DAT, JUMP_SLOT
                    symbol, value, weak = self.symbols[info >> 32]
                    if symbol in host.overrides:
                        value = host.trap(symbol)
                    else:
                        value = value or exports.get(symbol, 0)
                    if not value and not weak:
                        value = host.trap(symbol)
                else:
                    raise ValueError(f"{self.name}: unsupported relocation {kind}")
                struct.pack_into("<Q", image, offset, (value + addend) & MASK)
                self.relocations += 1
        for tag in self.elf.get_section_by_name(".dynamic").iter_tags("DT_INIT"):
            self.constructors.append(self.base + tag["d_ptr"])
        init = self.elf.get_section_by_name(".init_array")
        if init:
            for i in range(init["sh_addr"], init["sh_addr"] + init["sh_size"], 8):
                (fn,) = struct.unpack_from("<Q", image, i)
                if fn not in (0, MASK):
                    self.constructors.append(fn)
        for s in self.segments:
            if not s["p_memsz"]:
                continue
            start = s["p_vaddr"]
            end = start + s["p_memsz"]
            page = start & -PAGE
            flags = s["p_flags"]
            prot = (UC_PROT_READ if flags & 4 else 0) | (UC_PROT_WRITE if flags & 2 else 0)
            if flags & 1:
                prot |= UC_PROT_EXEC
            host.uc.mem_map(self.base + page, (end - page + PAGE - 1) & -PAGE, prot)
            for pos in range(start, start + s["p_filesz"], 1 << 22):
                host.uc.mem_write(self.base + pos, bytes(image[pos : min(pos + (1 << 22), end)]))
            if prot & UC_PROT_EXEC and not prot & UC_PROT_WRITE and getattr(host.uc, "cache", None):
                host.uc.register_image(self.name, self.base + page, (end - page + PAGE - 1) & -PAGE)
        del self.elf, self.segments, self.symbols


def load(host, apk, name):
    """Map the APK dependency graph, then initialize it in dependency order."""
    host.apk = apk
    libraries = {}
    ordered = []

    def visit(soname):
        if soname in libraries:
            return
        lib = Library(apk, soname, 0x100000000 + len(libraries) * 0x40000000)
        libraries[soname] = lib
        for dependency in lib.needed:
            if "lib/arm64-v8a/" + dependency in apk.NameToInfo:
                visit(dependency)
        ordered.append(lib)

    visit(name)
    exports = host.data_symbols.copy()
    for lib in libraries.values():
        for symbol, address in lib.exports.items():
            exports.setdefault(symbol, address)
    for lib in ordered:
        lib.link(host, exports)
    host.images = [(lib.base, lib.name) for lib in libraries.values()]
    for lib in ordered:
        for i, address in enumerate(lib.constructors):
            host.call(f"{lib.name} init[{i}]", address)
    return ordered
