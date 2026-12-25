"""Optional Win64 short-transfer accelerator for the pinned Unicorn 2.1.4 binding."""

import ctypes as ct
from pathlib import Path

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
    "pthread_mutex_lock": 10,
    "pthread_mutex_unlock": 11,
    "__strlen_chk": 12,
    "__memcpy_chk": 13,
    "__memmove_chk": 13,
    "__memset_chk": 14,
    "ldexpf": 15,
}
Callback = ct.CFUNCTYPE(None, ct.c_uint32)
UnaryCallback = ct.CFUNCTYPE(ct.c_uint64, ct.c_uint32, ct.c_uint64)


class Slot(ct.Structure):
    _fields_ = [("op", ct.c_uint32), ("reserved", ct.c_uint32), ("calls", ct.c_uint64)]


class Bridge(ct.Structure):
    _fields_ = [
        ("base", ct.c_uint64),
        ("count", ct.c_uint64),
        ("slots", ct.POINTER(Slot)),
        ("fallback", Callback),
        ("unary", UnaryCallback),
    ]


class FastCalls:
    """Same bounded transfers, heap and scheduler on both CPU backends."""

    def __init__(self, host, base, count, max_op):
        self.host = host
        self.max_op = max_op
        self.slots = (Slot * count)()
        self.bridge = Bridge(base, count, self.slots, Callback(self.fallback), UnaryCallback(self.unary))
        self.error = None

    def bind(self, address, name):
        op = OPS.get(name, 0)
        if op <= self.max_op:
            self.slots[(address - self.bridge.base) // 8].op = op

    def fallback(self, number):
        try:
            self.host.interrupt(self.host.uc, number, None)
        except BaseException as error:  # noqa: BLE001 - check() re-raises on the Python side
            # ctypes callbacks cannot propagate exceptions through C.
            self.error = error
            self.host.uc.emu_stop()

    def unary(self, operation, arg):
        try:
            if operation == OPS["malloc"]:
                return self.host.heap.malloc(arg)
            if operation == OPS["pthread_mutex_lock"]:
                return self.host.scheduler.lock(arg)
            if operation == OPS["pthread_mutex_unlock"]:
                return self.host.scheduler.unlock(arg)
            if operation != OPS["free"]:
                raise RuntimeError("unknown native operation")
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


class NativeLibc(FastCalls):
    def __init__(self, host, path, base, count):
        from unicorn import UcError

        self.abi_error = UcError
        self.lib = ct.CDLL(str(Path(path).resolve(strict=True)))
        self.lib.nl_libc_attach_v1.argtypes = [ct.c_void_p, ct.POINTER(Bridge), ct.POINTER(ct.c_size_t)]
        self.lib.nl_libc_detach.argtypes = [ct.c_void_p, ct.c_size_t]
        # Older v1 DLLs only know operations 1..9. Never send a new opcode to them.
        max_op = self.lib.nl_libc_max_operation() if hasattr(self.lib, "nl_libc_max_operation") else 9
        super().__init__(host, base, count, max_op)
        self.hook = ct.c_size_t()
        self.block_hook = ct.c_size_t()
        self.budget = ct.c_int64()
        # The Python binding doesn't expose a public accessor for uc_engine*.
        self.engine = host.uc._uch
        status = self.lib.nl_libc_attach_v1(self.engine, ct.byref(self.bridge), ct.byref(self.hook))
        if status:
            raise self.abi_error(status)

    def enable_block_budget(self):
        if self.block_hook.value:
            return
        if not hasattr(self.lib, "nl_libc_attach_budget"):
            raise ValueError("rebuild the Win64 accelerator for --fast")
        attach = self.lib.nl_libc_attach_budget
        attach.argtypes = [ct.c_void_p, ct.POINTER(ct.c_int64), ct.POINTER(ct.c_size_t)]
        status = attach(self.engine, ct.byref(self.budget), ct.byref(self.block_hook))
        if status:
            raise self.abi_error(status)
        self.host.scheduler.block_budget = self.budget

    def close(self):
        if self.block_hook.value:
            status = self.lib.nl_libc_detach(self.engine, self.block_hook)
            if status:
                raise self.abi_error(status)
            self.block_hook.value = 0
            self.host.scheduler.block_budget = None
        if self.hook.value:
            status = self.lib.nl_libc_detach(self.engine, self.hook)
            if status:
                raise self.abi_error(status)
            self.hook.value = 0
