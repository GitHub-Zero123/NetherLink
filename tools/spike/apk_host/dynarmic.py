"""Small adapter for the pinned Windows x64 A64 JIT. No Android or Unicorn runtime."""

import ctypes as ct
import hashlib
import weakref
from pathlib import Path

from .arm64 import (
    UC_ARM64_REG_D0,
    UC_ARM64_REG_FP,
    UC_ARM64_REG_LR,
    UC_ARM64_REG_PC,
    UC_ARM64_REG_S0,
    UC_ARM64_REG_SP,
    UC_ARM64_REG_TPIDR_EL0,
    UC_ARM64_REG_X0,
)
from .native_libc import Bridge, FastCalls

U64 = ct.c_uint64
PTR = ct.c_void_p
# x0..x30, SP, PC, TPIDR_EL0, 32 x 128-bit vectors, PSTATE/FPCR/FPSR/pad.
State = U64 * 100
_SPECIAL = {
    UC_ARM64_REG_FP: 29,
    UC_ARM64_REG_LR: 30,
    UC_ARM64_REG_SP: 31,
    UC_ARM64_REG_PC: 32,
    UC_ARM64_REG_TPIDR_EL0: 33,
}
_COUNTERS = (
    "baseline_blocks",
    "optimized_blocks",
    "restored_blocks",
    "persisted_regions",
    "cache_errors",
    "ticks",
)


def _open(path):
    lib = ct.CDLL(str(Path(path).resolve(strict=True)))

    def declare(name, result, *args):
        fn = getattr(lib, "nl_dyn_" + name)
        fn.argtypes = args
        fn.restype = result

    declare("create", PTR, ct.POINTER(Bridge), U64, ct.c_wchar_p)
    declare("destroy", None, PTR)
    declare("error", ct.c_char_p, PTR)
    declare("map", ct.c_int, PTR, U64, U64, ct.c_uint, ct.c_int)
    declare("copy", ct.c_int, PTR, U64, PTR, U64, ct.c_bool)
    declare("regions", U64, PTR, PTR, U64)
    declare("stop", None, PTR)
    declare("run", ct.c_int, PTR, PTR, ct.POINTER(U64), ct.c_bool)
    declare("register", ct.c_int, PTR, ct.c_char_p, U64, U64)
    declare("stats", ct.c_int, PTR, PTR)
    return lib


class Dynarmic(FastCalls):
    def __init__(self, host, dll, base, stop, cache=None):
        super().__init__(host, base, (stop - base) // 8, 15)
        self.lib = _open(dll)
        self.stop = stop
        self.cache = None
        if cache:
            self.cache = Path(cache).resolve()
            self.cache.mkdir(parents=True, exist_ok=True)
        self._engine = self.lib.nl_dyn_create(
            ct.byref(self.bridge), stop, str(self.cache) if self.cache else None
        )
        if not self._engine:
            raise RuntimeError("cannot initialize the Dynarmic A64 JIT")
        self._release = weakref.finalize(self, self.lib.nl_dyn_destroy, self.engine)
        self.state = State()
        self.switched = True
        self.running = self.stopped = False

    @property
    def engine(self):
        if self._engine is None:
            raise RuntimeError("Dynarmic CPU closed")
        return self._engine

    def close(self):
        if self.running:
            raise RuntimeError("cannot close an executing Dynarmic CPU")
        self._release()
        self._engine = None

    def _checked(self, status):
        if status < 0:
            raise RuntimeError(
                "Dynarmic: " + self.lib.nl_dyn_error(self.engine).decode(errors="replace")
            )
        return status

    def register_image(self, name, base, size):
        if self.cache:
            # Key the relocated image, not just its soname or the APK version.
            digest = hashlib.sha256()
            for offset in range(0, size, 4 << 20):
                digest.update(self.mem_read(base + offset, min(4 << 20, size - offset)))
            key = f"{name}:{base:x}:{digest.hexdigest()}".encode()
            self._checked(self.lib.nl_dyn_register(self.engine, key, base, size))

    def stats(self):
        out = (U64 * len(_COUNTERS))()
        self._checked(self.lib.nl_dyn_stats(self.engine, out))
        return dict(zip(_COUNTERS, out))

    def mem_map(self, addr, size, perms=7):
        self._checked(self.lib.nl_dyn_map(self.engine, addr, size, perms, 0))

    def mem_unmap(self, addr, size):
        self._checked(self.lib.nl_dyn_map(self.engine, addr, size, 0, 1))

    def mem_protect(self, addr, size, perms):
        self._checked(self.lib.nl_dyn_map(self.engine, addr, size, perms, 2))

    def mem_regions(self):
        count = self.lib.nl_dyn_regions(self.engine, None, 0)
        data = (U64 * (count * 3))()
        self.lib.nl_dyn_regions(self.engine, data, count)
        return [tuple(data[i : i + 3]) for i in range(0, len(data), 3)]

    def mem_read(self, addr, size):
        buf = ct.create_string_buffer(size)
        self._checked(self.lib.nl_dyn_copy(self.engine, addr, buf, size, False))
        return buf.raw

    def mem_write(self, addr, data):
        data = bytes(data)
        self._checked(self.lib.nl_dyn_copy(self.engine, addr, data, len(data), True))

    def context_save(self):
        return bytes(self.state)

    def context_restore(self, context):
        self.state = State.from_buffer_copy(context)
        self.switched = True

    @staticmethod
    def _index(reg):
        if UC_ARM64_REG_X0 <= reg < UC_ARM64_REG_X0 + 29:
            return reg - UC_ARM64_REG_X0
        if UC_ARM64_REG_D0 <= reg < UC_ARM64_REG_D0 + 32:
            return 34 + 2 * (reg - UC_ARM64_REG_D0)
        if UC_ARM64_REG_S0 <= reg < UC_ARM64_REG_S0 + 32:
            return 34 + 2 * (reg - UC_ARM64_REG_S0)
        return _SPECIAL[reg]

    def reg_read(self, reg):
        value = self.state[self._index(reg)]
        return value & 0xFFFFFFFF if UC_ARM64_REG_S0 <= reg < UC_ARM64_REG_S0 + 32 else value

    def reg_write(self, reg, value):
        i = self._index(reg)
        if i >= 34:
            self.state[i + 1] = 0
        self.state[i] = value & 0xFFFFFFFF if UC_ARM64_REG_S0 <= reg < UC_ARM64_REG_S0 + 32 else value

    def emu_stop(self):
        self.stopped = True
        if self.running:
            self.lib.nl_dyn_stop(self.engine)

    def emu_start(self, begin, until, *, count):
        if until != self.stop or not 0 < count <= (1 << 64) - 1 or self.running:
            raise ValueError("expected a live, bounded Dynarmic guest slice")
        self.stopped = False
        self.state[32] = begin
        budget = U64(count)
        while not self.stopped and budget.value and self.state[32] != until:
            self.running = True
            try:
                event = self.lib.nl_dyn_run(self.engine, self.state, ct.byref(budget), self.switched)
            finally:
                self.running = False
            self.switched = False
            self.check()
            self._checked(event)
            if event == 1:
                self.host.interrupt(self, 2, None)
            elif event != 3:
                break
