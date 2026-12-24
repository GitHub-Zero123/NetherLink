"""AArch64 process with a cooperative GameActivity bootstrap and no host syscall forwarding."""

import math
import os
import random
import struct
import time
import uuid
from collections import Counter
from zipfile import ZipFile

from jni import Jni
from loader import MASK, PAGE
from unicorn import (
    UC_ARCH_ARM64,
    UC_HOOK_INTR,
    UC_MODE_ARM,
    UC_PROT_EXEC,
    UC_PROT_READ,
    UC_PROT_WRITE,
    Uc,
    UcError,
)
from unicorn.arm64_const import (
    UC_ARM64_REG_LR,
    UC_ARM64_REG_PC,
    UC_ARM64_REG_S0,
    UC_ARM64_REG_S1,
    UC_ARM64_REG_SP,
    UC_ARM64_REG_TPIDR_EL0,
    UC_ARM64_REG_X0,
)

TRAPS = 0x100000
RETURN = 0x200000
STACK = 0x1000000
STACK_SIZE = 8 << 20
HEAP = 0x2000000
HEAP_SIZE = 128 << 20


def virtual_cpu_file(path):
    if path in (
        "/sys/devices/system/cpu/possible",
        "/sys/devices/system/cpu/present",
        "/sys/devices/system/cpu/online",
    ):
        return b"0\n"
    if path == "/proc/cpuinfo":
        return b"processor\t: 0\nFeatures\t: fp asimd\nCPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0xd03\nCPU revision\t: 0\n\n"


class Host:
    def __init__(self, overrides=()):
        cpu = self.uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        cpu.mem_map(STACK, STACK_SIZE, UC_PROT_READ | UC_PROT_WRITE)
        cpu.mem_map(HEAP, HEAP_SIZE, UC_PROT_READ | UC_PROT_WRITE)
        cpu.mem_map(TRAPS, RETURN - TRAPS + PAGE, UC_PROT_READ | UC_PROT_EXEC)
        self.top = HEAP
        self.allocations = {}
        self.traps = {}
        self.names = {}
        self.calls = Counter()
        self.overrides = set(overrides)
        self.logs = []
        self.keys = {}
        self.once_returns = []
        self.rng = random.Random(1)
        self.locale = self.blob(struct.pack("<Q", self.blob(b".\0")) + bytes(120))
        self.errno = self.alloc(4)
        self.files = {}
        self.asset_reads = []
        self.fds = {}
        self.worker_context = None
        self.worker = None
        self.waiting = None
        self.thread = 1
        self.pipes = {}
        self.loopers = {}
        self.jni = Jni(self)
        cpu.reg_write(UC_ARM64_REG_TPIDR_EL0, self.alloc(PAGE))
        cpu.hook_add(UC_HOOK_INTR, self.interrupt)

    def alloc(self, size, align=16):
        if align <= 0 or align & (align - 1):
            raise RuntimeError("invalid guest allocation alignment")
        address = (self.top + align - 1) & -align
        self.top = address + max(1, size)
        if self.top > HEAP + HEAP_SIZE:
            raise RuntimeError("guest heap exhausted")
        self.allocations[address] = size
        return address

    def blob(self, data):
        address = self.alloc(len(data))
        self.uc.mem_write(address, data)
        return address

    def read(self, ptr, size):
        if size > HEAP_SIZE:
            raise RuntimeError("oversized guest read")
        return bytes(self.uc.mem_read(ptr, size)) if size else b""

    def cstr(self, ptr):
        data = bytearray()
        while len(data) < 65536:
            chunk = self.read(ptr, min(128, PAGE - ptr % PAGE))
            part, nul, _ = chunk.partition(b"\0")
            data.extend(part)
            if nul:
                return bytes(data)
            ptr += len(chunk)
        raise RuntimeError("unterminated guest string")

    def text(self, ptr):
        return self.cstr(ptr).decode("utf8", "replace")

    def trap(self, name):
        if name not in self.traps:
            address = TRAPS + 8 * len(self.traps)
            if address >= RETURN:
                raise RuntimeError("too many imports")
            self.uc.mem_write(address, struct.pack("<II", 0xD4000001, 0xD65F03C0))  # svc #0; ret
            self.traps[name] = address
            self.names[address] = name
        return self.traps[name]

    def table(self, prefix, count):
        slots = [self.trap(f"{prefix}:{i}") for i in range(count)]
        return self.blob(struct.pack("<Q", self.blob(struct.pack(f"<{count}Q", *slots))))

    def interrupt(self, cpu, number, _):
        pc = cpu.reg_read(UC_ARM64_REG_PC)
        name = self.names.get(pc - 4)
        if number != 2 or not name:
            raise RuntimeError(f"unexpected guest interrupt {number}")
        self.calls[name] += 1
        args = [cpu.reg_read(UC_ARM64_REG_X0 + i) for i in range(4)]
        result = self.dispatch(name, *args)
        cpu.reg_write(UC_ARM64_REG_X0, result & MASK)

    def call(self, label, address, *args):
        cpu = self.uc
        if len(args) > 8:
            raise ValueError("stack arguments not supported")
        cpu.reg_write(UC_ARM64_REG_SP, STACK + STACK_SIZE - 256)
        cpu.reg_write(UC_ARM64_REG_LR, RETURN)
        for i, arg in enumerate(args):
            cpu.reg_write(UC_ARM64_REG_X0 + i, arg)
        try:
            self.resume(address)
        except (RuntimeError, UcError, KeyError, ValueError) as exc:
            pc = cpu.reg_read(UC_ARM64_REG_PC)
            lr = cpu.reg_read(UC_ARM64_REG_LR)
            raise RuntimeError(f"{label} @ {address:#x}: {exc} (pc={pc:#x}, lr={lr:#x})") from exc
        return cpu.reg_read(UC_ARM64_REG_X0)

    def resume(self, address):
        cpu = self.uc
        while True:
            self.switch = False
            cpu.emu_start(address, RETURN, count=20_000_000)
            if not self.switch:
                if cpu.reg_read(UC_ARM64_REG_PC) != RETURN:
                    raise RuntimeError("instruction limit reached")
                return
            # Cooperative startup handshake. Only switch on a matching wait / broadcast.
            if self.thread == 1:
                main = cpu.context_save()
                self.thread = 2
                address, arg = self.worker
                cpu.reg_write(UC_ARM64_REG_X0, arg)
                cpu.reg_write(UC_ARM64_REG_SP, STACK + STACK_SIZE // 2)
                cpu.reg_write(UC_ARM64_REG_TPIDR_EL0, self.alloc(PAGE))
                cpu.reg_write(UC_ARM64_REG_LR, RETURN)
            else:
                self.worker_context = cpu.context_save()
                self.thread = 1
                cpu.context_restore(main)
                address = cpu.reg_read(UC_ARM64_REG_PC)

    def resume_worker(self):
        if not self.worker_context:
            raise RuntimeError("no suspended worker")
        self.thread = 2
        self.waiting = None
        self.uc.context_restore(self.worker_context)
        self.resume(self.uc.reg_read(UC_ARM64_REG_PC))

    def first_vararg(self, va):
        # AAPCS64 va_list: first GP argument lives in the register save area or on stack.
        stack, top, _, offset, _ = struct.unpack("<QQQii", self.read(va, 32))
        return struct.unpack("<Q", self.read(top + offset if offset < 0 else stack, 8))[0]

    def dispatch(self, name, a, b, c, d):
        write = self.uc.mem_write
        if name.startswith(("vm:", "jni:")):
            return self.jni.dispatch(name, a, b, c, d)
        if name.startswith(("ALooper", "AAsset", "AConfiguration", "__android_log")) or name in (
            "pipe",
            "fcntl",
        ):
            return self.android(name, a, b, c, d)
        if name.startswith("pthread_") or name == "gettid":
            return self.pthread(name, a, b, c, d)
        if name in ("nextafterf", "sincosf", "sinf", "cosf"):
            return self.math(name, a, b, c, d)
        if name in (
            "open",
            "__open_2",
            "fopen",
            "access",
            "stat",
            "opendir",
            "readlink",
            "mkdir",
            "unlink",
            "rmdir",
            "read",
            "__read_chk",
            "close",
        ):
            return self.file_io(name, a, b, c, d)
        if name == "syscall" and a == 178:
            return self.thread
        if name in ("free", "__cxa_atexit", "sigaction", "freelocale"):
            return 0
        if name == "dlerror":
            error = getattr(self, "link_error", 0)
            self.link_error = 0
            return error
        if name == "dlopen" and a:
            self.link_error = self.blob(b"dynamic loading unavailable\0")
            return 0
        if name == "getpid":
            return 1
        if name in ("malloc", "calloc", "memalign", "realloc"):
            if name == "memalign":
                return self.alloc(b, a)
            if name == "realloc":
                new = self.alloc(b)
                if a:
                    write(new, self.read(a, min(self.allocations[a], b)))
                return new
            return self.alloc(a * b if name == "calloc" else a)
        if name in ("__memcpy_chk", "__memmove_chk", "__memset_chk") and c > d:
            raise RuntimeError(f"{name}: guest buffer too small")
        if name in ("memcpy", "memmove", "__memcpy_chk", "__memmove_chk"):
            write(a, self.read(b, c))
            return a
        if name in ("memset", "__memset_chk"):
            if c > HEAP_SIZE:
                raise RuntimeError("oversized guest memset")
            write(a, bytes([b & 255]) * c)
            return a
        if name == "strlen":
            return len(self.cstr(a))
        if name in ("strcmp", "memcmp"):
            x, y = (
                (self.read(a, c), self.read(b, c)) if name == "memcmp" else (self.cstr(a), self.cstr(b))
            )
            return (x > y) - (x < y)
        if name == "clock_gettime":
            ns = time.monotonic_ns() if a else time.time_ns()
            write(b, struct.pack("<qq", *divmod(ns, 10**9)))
            return 0
        if name == "getauxval":
            return {6: PAGE, 16: 3, 26: 0}.get(a, 0)
        if name == "syscall":
            raise RuntimeError(f"unhandled syscall {a}")
        if name == "__system_property_get":
            write(b, b"\0")
            return 0
        if name == "newlocale":
            return self.alloc(256)
        if name == "uselocale":
            return MASK
        if name == "mbtowc":
            if not b:
                return 0
            ch = self.read(b, 1)[0]
            if not c or ch > 127:
                return -1
            if a:
                write(a, struct.pack("<I", ch))
            return int(ch != 0)
        if name == "__ctype_get_mb_cur_max":
            return 1
        if name == "__errno":
            return self.errno
        if name in self.overrides or name == "getenv":
            return 0
        if name == "getpagesize":
            return PAGE
        if name in ("localtime_r", "gmtime_r"):
            # Present UTC consistently, without forwarding the Windows CRT's struct tm.
            (seconds,) = struct.unpack("<q", self.read(a, 8))
            t = time.gmtime(seconds)
            write(
                b,
                struct.pack(
                    "<9i4xqQ",
                    t.tm_sec,
                    t.tm_min,
                    t.tm_hour,
                    t.tm_mday,
                    t.tm_mon - 1,
                    t.tm_year - 1900,
                    (t.tm_wday + 1) % 7,
                    t.tm_yday - 1,
                    0,
                    0,
                    self.blob(b"UTC\0"),
                ),
            )
            return b
        if name in ("strftime", "strftime_l"):
            sec, minute, hour, day, month, year, wday, yday, dst = struct.unpack("<9i", self.read(d, 36))
            stamp = (year + 1900, month + 1, day, hour, minute, sec, (wday + 6) % 7, yday + 1, dst)
            data = time.strftime(self.text(c), stamp).encode()
            if len(data) >= b:
                return 0
            write(a, data + b"\0")
            return len(data)
        if name == "time":
            now = int(time.time())
            if a:
                write(a, struct.pack("<q", now))
            return now
        if name == "localeconv":
            return self.locale
        if name == "srand":
            self.rng.seed(a)
            return 0
        if name == "rand":
            return self.rng.randrange(1 << 31)
        if name == "posix_memalign":
            write(a, struct.pack("<Q", self.alloc(c, b)))
            return 0
        if name == "strerror_r":
            # Minimal C-locale fallback.
            msg = f"errno {a}".encode() + b"\0"
            write(b, msg[:c])
            return 0 if len(msg) <= c else 34
        if name in ("__strncpy_chk2", "strncpy") and c <= 65536 and (name == "strncpy" or c <= d):
            write(a, self.cstr(b)[:c].ljust(c, b"\0"))
            return a
        if name in ("strrchr", "strchr"):
            data = self.cstr(a) + b"\0"
            idx = data.rfind(b & 255) if name == "strrchr" else data.find(b & 255)
            return a + idx if idx >= 0 else 0
        if name == "sysconf":
            return {0x27: PAGE, 0x28: PAGE, 0x60: 1, 0x61: 1}.get(a, -1)
        if name == "mmap" and not a and c == 3 and d == 0x22:
            return self.alloc((b + PAGE - 1) & -PAGE, PAGE)
        if name == "strcpy":
            write(a, self.cstr(b) + b"\0")
            return a
        if name == "sscanf" and self.cstr(b) == b"%8x-%4hx-%4hx-%2hhx%2hhx-" + b"%2hhx" * 6:
            try:
                data = uuid.UUID(self.text(a)).bytes_le
            except ValueError:
                return 0
            slots = [self.uc.reg_read(UC_ARM64_REG_X0 + i) for i in range(2, 8)]
            slots.extend(struct.unpack("<5Q", self.read(self.uc.reg_read(UC_ARM64_REG_SP), 40)))
            pos = 0
            for ref, size in zip(slots, [4, 2, 2] + [1] * 8):
                write(ref, data[pos : pos + size])
                pos += size
            return 11
        if name == "strerror":
            return self.blob(f"errno {a}\0".encode())
        if name == "strnlen":
            return len(self.read(a, min(65536, b)).partition(b"\0")[0])
        if name == "strncmp":
            x, y = self.cstr(a)[:c], self.cstr(b)[:c]
            return (x > y) - (x < y)
        if name == "memchr":
            idx = self.read(a, c).find(b & 255)
            return a + idx if idx >= 0 else 0
        if name == "vsnprintf":
            fmt = self.cstr(c)
            if b"%" not in fmt:
                output = fmt
            elif fmt.count(b"%") == 1 and b"%s" in fmt:
                output = fmt.replace(b"%s", self.cstr(self.first_vararg(d)))
            else:
                raise RuntimeError(f"unsupported vsnprintf format {fmt!r}")
            if b:
                write(a, output[: b - 1] + b"\0")
            return len(output)
        if name == "__vsnprintf_chk":
            fmt = self.text(self.uc.reg_read(UC_ARM64_REG_X0 + 4))
            if fmt.startswith("/sys/devices/system/cpu/cpu%u/") and fmt.count("%") == 1 and b <= d:
                va = self.uc.reg_read(UC_ARM64_REG_X0 + 5)
                value = self.first_vararg(va) & 0xFFFFFFFF
                path = (fmt % value).encode()
                if b:
                    write(a, path[: b - 1] + b"\0")
                return len(path)
            if b <= d:
                return self.dispatch(
                    "vsnprintf",
                    a,
                    b,
                    self.uc.reg_read(UC_ARM64_REG_X0 + 4),
                    self.uc.reg_read(UC_ARM64_REG_X0 + 5),
                )
            raise RuntimeError(f"vsnprintf {fmt}")
        if name == "qsort" and b <= 1:
            return 0
        raise RuntimeError(f"unimplemented import {name}")

    def android(self, name, a, b, c, d):
        write = self.uc.mem_write
        if name in ("__android_log_print", "__android_log_write", "__android_log_vprint"):
            self.logs.append((self.text(b), self.text(c)))
            return 1
        if name in ("ALooper_forThread", "ALooper_prepare"):
            if self.thread not in self.loopers:
                self.loopers[self.thread] = self.alloc(8)
            return self.loopers[self.thread]
        if name == "ALooper_acquire":
            return 0
        if name == "ALooper_addFd":
            return 1
        if name == "AAssetManager_fromJava":
            return self.jni.assets
        if name == "pipe":
            fd = 10 + 2 * len(self.pipes)
            self.pipes[fd] = bytearray()
            write(a, struct.pack("<ii", fd, fd + 1))
            return 0
        if name == "fcntl":
            return 0
        if name == "AConfiguration_new":
            return self.alloc(256)
        if name == "AConfiguration_fromAssetManager":
            return 0
        if name in ("AConfiguration_getLanguage", "AConfiguration_getCountry"):
            write(b, b"zh" if name.endswith("Language") else b"CN")
            return 0
        if name == "AAssetManager_open" and a == self.jni.assets:
            path = "assets/" + self.text(b)
            with ZipFile(self.apk) as apk:
                if path not in apk.NameToInfo:
                    self.asset_reads.append((path, None))
                    return 0
                size = apk.getinfo(path).file_size
                self.asset_reads.append((path, size))
                if size > HEAP_SIZE:
                    raise RuntimeError(f"oversized asset: {path}")
                ref = self.alloc(8)
                self.files[ref] = (apk.read(path), 0)
                return ref
        if name == "AAsset_close":
            del self.files[a]
            return 0
        if name in ("AAsset_getLength", "AAsset_getLength64"):
            return len(self.files[a][0])
        if name == "AAsset_read":
            data, pos = self.files[a]
            part = data[pos : pos + c]
            write(b, part)
            self.files[a] = (data, pos + len(part))
            return len(part)
        raise RuntimeError(f"unimplemented import {name}")

    def pthread(self, name, a, b, c, d):
        write = self.uc.mem_write
        if name in (
            "pthread_mutex_init",
            "pthread_mutex_lock",
            "pthread_mutex_unlock",
            "pthread_mutex_destroy",
            "pthread_cond_init",
        ):
            return 0
        if name in ("gettid", "pthread_self"):
            return self.thread
        if name == "pthread_create" and not self.worker:
            self.worker = (c, d)
            write(a, struct.pack("<Q", 2))
            return 0
        if name == "pthread_cond_wait" and self.thread == 1 and self.worker and not self.waiting:
            self.waiting = a
            self.switch = True
            self.uc.emu_stop()
            return 0
        if name == "pthread_cond_broadcast" and self.thread == 2 and self.waiting == a:
            self.switch = True
            self.uc.emu_stop()
            return 0
        if name in (
            "pthread_cond_broadcast",
            "pthread_cond_destroy",
            "pthread_cond_signal",
            "pthread_mutexattr_init",
            "pthread_mutexattr_destroy",
            "pthread_mutexattr_settype",
        ):
            return 0
        if name == "pthread_once_done" and self.once_returns:
            self.uc.reg_write(UC_ARM64_REG_LR, self.once_returns.pop())
            return 0
        if name == "pthread_once":
            if self.read(a, 4) == bytes(4):
                write(a, struct.pack("<I", 2))
                # The guest initializer returns void. Restore the caller's LR and return 0.
                self.once_returns.append(self.uc.reg_read(UC_ARM64_REG_LR))
                self.uc.reg_write(UC_ARM64_REG_LR, self.trap("pthread_once_done"))
                self.uc.reg_write(UC_ARM64_REG_PC, b)
            return 0
        if name == "pthread_key_create":
            key = len(self.keys) + 1
            self.keys[key] = {}
            write(a, struct.pack("<I", key))
            return 0
        if name == "pthread_setspecific":
            self.keys[a][self.thread] = b
            return 0
        if name == "pthread_getspecific":
            return self.keys[a].get(self.thread, 0)
        if name == "pthread_key_delete":
            return 0
        if name in ("pthread_condattr_init", "pthread_condattr_setclock", "pthread_condattr_destroy"):
            return 0
        if name in (
            "pthread_rwlock_init",
            "pthread_rwlock_rdlock",
            "pthread_rwlock_wrlock",
            "pthread_rwlock_unlock",
            "pthread_rwlock_destroy",
        ):
            return 0
        if name in ("pthread_attr_init", "pthread_attr_setdetachstate"):
            return 0
        if name in ("pthread_setname_np", "pthread_attr_setstacksize", "pthread_attr_destroy"):
            return 0
        raise RuntimeError(f"unimplemented import {name}")

    def file_io(self, name, a, b, c, d):
        write = self.uc.mem_write
        if name in (
            "open",
            "__open_2",
            "fopen",
            "access",
            "stat",
            "opendir",
            "readlink",
            "mkdir",
            "unlink",
            "rmdir",
        ):
            path = self.text(a)
            if name in ("open", "__open_2"):
                data = virtual_cpu_file(path)
                if data is not None:
                    fd = max([100, *self.fds]) + 1
                    self.fds[fd] = data
                    return fd
            if name == "open" and self.cstr(a) == b"/dev/urandom":
                return 9
            write(self.errno, struct.pack("<I", 2))
            return 0 if name in ("fopen", "opendir") else -1
        if name == "read" and a == 9 and c <= 65536:
            write(b, os.urandom(c))
            return c
        if name == "close" and a == 9:
            return 0
        if name == "__read_chk" and c > d:
            raise RuntimeError("__read_chk: guest buffer too small")
        if name in ("read", "__read_chk") and a in self.fds:
            data = self.fds[a][:c]
            self.fds[a] = self.fds[a][c:]
            if data:
                write(b, data)
            return len(data)
        if name == "close" and a in self.fds:
            del self.fds[a]
            return 0
        raise RuntimeError(f"unimplemented import {name}")

    def math(self, name, a, b, c, d):
        write = self.uc.mem_write
        if name == "nextafterf":
            bits = self.uc.reg_read(UC_ARM64_REG_S0)
            target = self.uc.reg_read(UC_ARM64_REG_S1)
            x, y = struct.unpack("<ff", struct.pack("<II", bits, target))
            if math.isnan(y) or x == y:
                bits = target
            elif x == 0:
                bits = (target & 0x80000000) | 1
            elif not math.isnan(x):
                bits += 1 if (x < y) == (x > 0) else -1
            self.uc.reg_write(UC_ARM64_REG_S0, bits)
            return 0
        if name in ("sincosf", "sinf", "cosf"):
            (x,) = struct.unpack("<f", struct.pack("<I", self.uc.reg_read(UC_ARM64_REG_S0)))
            if name == "sincosf":
                write(a, struct.pack("<f", math.sin(x)))
                write(b, struct.pack("<f", math.cos(x)))
            else:
                value = math.sin(x) if name == "sinf" else math.cos(x)
                self.uc.reg_write(UC_ARM64_REG_S0, struct.unpack("<I", struct.pack("<f", value))[0])
            return 0
        raise RuntimeError(f"unimplemented import {name}")
