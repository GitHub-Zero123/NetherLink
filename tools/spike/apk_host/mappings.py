"""Bounded anonymous guest mappings, including large PROT_NONE reservations."""

from .loader import PAGE

LOW = 1 << 36
HIGH = 1 << 47
LIMIT = 256 << 20


class Mappings:
    def __init__(self, cpu):
        self.cpu = cpu
        self.regions = []  # half-open (start,end,permissions); None means not backed
        self.committed = 0
        self.peak_reserved = 0

    def _range(self, start, end):
        return [
            (max(lo, start), min(hi, end), mode)
            for lo, hi, mode in self.regions
            if lo < end and hi > start
        ]

    def _replace(self, start, end, segments):
        kept = []
        for lo, hi, mode in self.regions:
            if hi <= start or lo >= end:
                kept.append((lo, hi, mode))
            else:
                if lo < start:
                    kept.append((lo, start, mode))
                if end < hi:
                    kept.append((end, hi, mode))
        self.regions = sorted(kept + segments)
        self.committed = sum(hi - lo for lo, hi, mode in self.regions if mode is not None)
        self.peak_reserved = max(self.peak_reserved, sum(hi - lo for lo, hi, _ in self.regions))

    def _gap(self, size):
        start = LOW
        for lo, hi, _ in self.regions:
            if start + size <= lo:
                break
            start = hi
        return start

    def dispatch(self, name, start, length, prot, flags):
        size = (length + PAGE - 1) & -PAGE
        if not size or size > HIGH - LOW:
            raise RuntimeError("invalid mapping size")
        if name == "mmap":
            if flags & ~0x4010 != 0x22:
                raise RuntimeError(f"unsupported mmap flags {flags:#x}")
            if not flags & 0x10:
                start &= -PAGE
                if start < LOW or start + size > HIGH or self._range(start, start + size):
                    start = self._gap(size)
        end = start + size
        # Loaded DSOs sometimes reassert RW on their own data pages. Only
        # acknowledge an exact no-op, never grant permissions outside mmap.
        if (
            name == "mprotect"
            and start < LOW
            and not start % PAGE
            and prot == 3
            and any(
                lo <= start and end <= hi + 1 and mode == prot for lo, hi, mode in self.cpu.mem_regions()
            )
        ):
            return 0
        if start % PAGE or start < LOW or end > HIGH:
            raise RuntimeError(f"invalid mapping address {start:#x}")
        old = self._range(start, end)
        if name != "mmap" and sum(hi - lo for lo, hi, _ in old) != size:
            raise RuntimeError(f"{name} outside reserved guest memory")
        if name == "madvise":
            if prot == 4:  # MADV_DONTNEED: discard contents of private pages
                for lo, hi, mode in old:
                    if mode is not None:
                        self.cpu.mem_unmap(lo, hi - lo)
                        self.cpu.mem_map(lo, hi - lo, mode)
            elif prot not in (0, 1, 2, 3, 14, 15):
                raise RuntimeError(f"unsupported madvise {prot}")
            return 0
        if name != "munmap" and prot & ~7:
            raise RuntimeError("invalid memory protection")
        backed = sum(hi - lo for lo, hi, mode in old if mode is not None)
        if name != "munmap" and prot and self.committed + size - backed > LIMIT:
            raise RuntimeError("guest mapping commit limit")
        if name == "mprotect":
            # Existing pages keep their data even when access is temporarily revoked.
            new = []
            for lo, hi, mode in old:
                if mode is not None:
                    self.cpu.mem_protect(lo, hi - lo, prot)
                elif prot:
                    self.cpu.mem_map(lo, hi - lo, prot)
                new.append((lo, hi, prot if prot or mode is not None else None))
            self._replace(start, end, new)
            return 0
        for lo, hi, mode in old:
            if mode is not None:
                self.cpu.mem_unmap(lo, hi - lo)
        if name == "munmap":
            self._replace(start, end, [])
            return 0
        if prot:
            self.cpu.mem_map(start, size, prot)
        self._replace(start, end, [(start, end, prot or None)])
        return start
