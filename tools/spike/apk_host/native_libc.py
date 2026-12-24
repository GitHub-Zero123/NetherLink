"""Optional Win64 short-transfer accelerator for the pinned Unicorn 2.1.4 binding."""

import ctypes as ct
from pathlib import Path

from unicorn import UcError

# Operation numbers match win64/guest_libc.cpp. Missing imports retain Python semantics.
OPS = {
    "memcpy": 1,
    "memmove": 1,
    "memset": 2,
    "memcmp": 3,
    "memchr": 4,
    "strlen": 5,
    "strcmp": 6,
    "strncmp": 7,
    "malloc": 8,
    "free": 9,
}
Callback = ct.CFUNCTYPE(None, ct.c_uint32)
HeapCallback = ct.CFUNCTYPE(ct.c_uint64, ct.c_uint32, ct.c_uint64)


class Slot(ct.Structure):
    _fields_ = [("op", ct.c_uint32), ("reserved", ct.c_uint32), ("calls", ct.c_uint64)]


class Bridge(ct.Structure):
    _fields_ = [
        ("base", ct.c_uint64),
        ("count", ct.c_uint64),
        ("slots", ct.POINTER(Slot)),
        ("fallback", Callback),
        ("heap", HeapCallback),
    ]


class NativeLibc:
    def __init__(self, host, path, base, count):
        self.host = host
        self.lib = ct.CDLL(str(Path(path).resolve(strict=True)))
        self.lib.nl_libc_attach_v1.argtypes = [ct.c_void_p, ct.POINTER(Bridge), ct.POINTER(ct.c_size_t)]
        self.lib.nl_libc_detach.argtypes = [ct.c_void_p, ct.c_size_t]
        self.slots = (Slot * count)()
        self.bridge = Bridge(base, count, self.slots, Callback(self.fallback), HeapCallback(self.heap))
        self.error = None
        self.hook = ct.c_size_t()
        # The Python binding doesn't expose a public accessor for uc_engine*.
        self.engine = host.uc._uch
        status = self.lib.nl_libc_attach_v1(self.engine, ct.byref(self.bridge), ct.byref(self.hook))
        if status:
            raise UcError(status)

    def bind(self, address, name):
        self.slots[(address - self.bridge.base) // 8].op = OPS.get(name, 0)

    def fallback(self, number):
        try:
            self.host.interrupt(self.host.uc, number, None)
        except BaseException as error:  # noqa: BLE001 - check() re-raises on the Python side
            # ctypes callbacks cannot propagate exceptions through C.
            self.error = error
            self.host.uc.emu_stop()

    def heap(self, operation, arg):
        try:
            if operation == OPS["malloc"]:
                return self.host.heap.malloc(arg)
            self.host.heap.free(arg)
        except BaseException as error:  # noqa: BLE001 - never unwind through a C callback
            self.error = error
            self.host.uc.emu_stop()
        return 0

    def check(self):
        if self.error is not None:
            error, self.error = self.error, None
            raise error

    def counts(self):
        return {
            name: self.slots[(self.host.traps[name] - self.bridge.base) // 8].calls
            for name in OPS
            if name in self.host.traps
        }

    def close(self):
        if self.hook.value:
            status = self.lib.nl_libc_detach(self.engine, self.hook)
            if status:
                raise UcError(status)
            self.hook.value = 0
