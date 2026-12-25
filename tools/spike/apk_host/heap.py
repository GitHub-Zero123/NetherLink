"""Bounded guest arena. Runtime handles and C allocations have different lifetimes."""

from array import array
from bisect import bisect_right
from collections import defaultdict

from unicorn import UC_PROT_READ, UC_PROT_WRITE

BASE = 0x40000000  # Above all guest thread stacks, below the DSOs at 4 GiB.
INITIAL = 128 << 20
LIMIT = 2560 << 20  # On demand; leave 512 MiB before the first DSO at 4 GiB.
CHUNK = 16 << 20


class GuestHeap:
    def __init__(self, cpu):
        self.cpu = cpu
        self.top = BASE
        self.end = BASE + INITIAL
        self.cpu.mem_map(BASE, INITIAL, UC_PROT_READ | UC_PROT_WRITE)
        self.starts = array("I")  # Guest arena addresses are below 2**32.
        self.sizes = {}
        self.free_lists = defaultdict(list)
        self.reused = 0

    def alloc(self, size, align=16):
        """Monotonic storage for JNI handles and other host-owned guest data."""
        if size < 0 or align <= 0 or align & (align - 1):
            raise RuntimeError("invalid guest allocation")
        address = (self.top + align - 1) & -align
        top = address + max(1, size)
        if top > BASE + LIMIT:
            raise RuntimeError("guest heap exhausted")
        if top > self.end:
            growth = (top - self.end + CHUNK - 1) & -CHUNK
            self.cpu.mem_map(self.end, growth, UC_PROT_READ | UC_PROT_WRITE)
            self.end += growth
        self.top = top
        return address

    @staticmethod
    def capacity(size):
        if size <= 4096:
            return (max(1, size) + 15) & -16
        # Texture decode buffers differ by a few bytes. Use 16 classes per
        # doubling instead of retaining a separate free list every 16 bytes.
        step = 1 << (size.bit_length() - 5)
        return (size + step - 1) & -step

    def malloc(self, size, *, clear=False, align=16):
        if size < 0 or align <= 0 or align & (align - 1):
            raise RuntimeError("invalid guest allocation")
        capacity = self.capacity(size)
        # Never use a block with a weaker alignment than requested.
        available = self.free_lists.get(capacity) if align == 16 else None
        if available:
            address = available.pop()
            self.reused += 1
            if clear:
                self.cpu.mem_write(address, bytes(size))
        else:
            address = self.alloc(capacity, max(16, align))
            self.starts.append(address)
        self.sizes[address] = size
        return address

    def free(self, address):
        if not address:
            return
        if address not in self.sizes:
            raise RuntimeError(f"invalid guest free {address:#x}")
        size = self.sizes.pop(address)
        self.free_lists[self.capacity(size)].append(address)

    def realloc(self, address, size):
        if not address:
            return self.malloc(size)
        if not size:
            self.free(address)
            return 0
        old = self.sizes[address]
        if self.capacity(old) == self.capacity(size):
            self.sizes[address] = size
            return address
        new = self.malloc(size)
        count = min(old, size)
        if count:
            self.cpu.mem_write(new, bytes(self.cpu.mem_read(address, count)))
        self.free(address)
        return new

    def remaining(self, address):
        """Extent for client-side GLES vertices, also for interior pointers."""
        i = bisect_right(self.starts, address) - 1
        if i < 0:
            return 0
        start = self.starts[i]
        return max(0, self.sizes.get(start, 0) - (address - start))

    def stats(self):
        return {
            "arena_bytes": self.top - BASE,
            "mapped_bytes": self.end - BASE,
            "live_malloc_bytes": sum(self.sizes.values()),
            "reuses": self.reused,
        }
