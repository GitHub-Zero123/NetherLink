"""AArch64 process with a cooperative GameActivity bootstrap and no host syscall forwarding."""

import math
import os
import random
import re
import struct
import time
import uuid
from collections import Counter
from pathlib import PurePosixPath

from . import arm64
from .adapters import MissingAdapter
from .arm64 import (
    UC_ARM64_REG_D0,
    UC_ARM64_REG_LR,
    UC_ARM64_REG_PC,
    UC_ARM64_REG_S0,
    UC_ARM64_REG_S1,
    UC_ARM64_REG_SP,
    UC_ARM64_REG_X0,
    UC_PROT_EXEC,
    UC_PROT_READ,
    UC_PROT_WRITE,
)
from .assets import ApkAssets, AssetProvider, asset_path
from .file_api import IMPORTS as FILE_IMPORTS
from .file_api import FileAPI, urandom_stat
from .heap import INITIAL as HEAP_SIZE
from .heap import GuestHeap
from .jni import Jni
from .loader import MASK, PAGE
from .mappings import Mappings
from .memory_volume import app_filesystem
from .native_libc import NativeLibc
from .polling import Polling
from .scheduler import Scheduler
from .vfs import FileSystem

TRAPS = 0x100000
RETURN = 0x200000
STACK = 0x1000000
STACK_SIZE = 8 << 20


def virtual_cpu_file(path):
    if path in (
        "/sys/devices/system/cpu/possible",
        "/sys/devices/system/cpu/present",
        "/sys/devices/system/cpu/online",
    ):
        return b"0\n"
    if path == "/proc/cpuinfo":
        return b"processor\t: 0\nFeatures\t: fp asimd\nCPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0xd03\nCPU revision\t: 0\n\n"


class VarArgs:
    """AAPCS64 va_list: separate register banks spill to a common stack."""

    def __init__(self, host, address):
        self.host = host
        self.stack, self.gp, self.fp, self.goff, self.foff = struct.unpack(
            "<QQQii", host.read(address, 32)
        )

    def _spill(self):
        addr = self.stack
        self.stack += 8
        return addr

    def __iter__(self):
        return self

    def __next__(self):
        if self.goff < 0:
            addr = self.gp + self.goff
            self.goff += 8
        else:
            addr = self._spill()
        return struct.unpack("<Q", self.host.read(addr, 8))[0]

    def double(self):
        if self.foff < 0:
            addr = self.fp + self.foff
            self.foff += 16
        else:
            addr = self._spill()
        return struct.unpack("<d", self.host.read(addr, 8))[0]


class Host:
    on_missing = None

    def __init__(
        self,
        overrides=(),
        *,
        fs: FileSystem | None = None,
        assets: AssetProvider | None = None,
        native_libc=None,
        dynarmic=None,
        jit_cache=None,
    ):
        if dynarmic and native_libc:
            raise ValueError("Dynarmic includes its own short-call adapter; omit --native-libc")
        if jit_cache and not dynarmic:
            raise ValueError("--jit-cache requires --dynarmic")
        self.cpu_backend = "dynarmic" if dynarmic else "unicorn"
        if dynarmic:
            from .dynarmic import Dynarmic

            cpu = self.uc = Dynarmic(self, dynarmic, TRAPS, RETURN, jit_cache)
        else:
            cpu = self.uc = arm64.unicorn_cpu()
        cpu.mem_map(STACK, STACK_SIZE, UC_PROT_READ | UC_PROT_WRITE)
        self.heap = GuestHeap(cpu)
        cpu.mem_map(TRAPS, RETURN - TRAPS + PAGE, UC_PROT_READ | UC_PROT_EXEC)
        self.mappings = Mappings(cpu)
        self.traps = {}
        self.names = {}
        self.calls = Counter()
        self.overrides = set(overrides)
        self.profiler = self.alloc(PAGE) if "_ZN5tracy11GetProfilerEv" in self.overrides else 0
        self.logs = []
        self.signals = {}
        self.environment = {}
        self.keys = {}
        self.rng = random.Random(1)
        # C locale: lconv contains ten non-null strings, even for absent separators.
        decimal = self.blob(b".\0")
        self.locale = self.blob(
            struct.pack("<10Q", decimal, *([decimal + 1] * 9)) + b"\x7f" * 14 + bytes(2)
        )
        self.files = {}
        self.asset_dirs = {}
        self.asset_reads = []
        self.fs = fs if fs is not None else app_filesystem()
        self.file_api = FileAPI(self)
        self.sorts = {}
        self.jumps = {}
        self.images = []
        self.phdrs = []
        self.phdr_iters = {}
        self.asset_provider = assets
        self.asset_copies = []
        self.space_queries = []
        self.fds = {}
        self.scheduler = Scheduler(self, STACK + STACK_SIZE, RETURN)
        self.io = Polling(self)
        self.loopers = {}
        self.fd_sources = {}
        self.events = []
        self.surface = self.alloc(8)
        self.window = self.alloc(8)
        self.until_ready = False
        self.native_libc = cpu if dynarmic else None
        self.jni = Jni(self)
        streams = self.alloc(PAGE)
        self.data_symbols = {"__sF": streams, "environ": self.blob(struct.pack("<Q", self.alloc(8)))}
        for i, name in enumerate(("stdin", "stdout", "stderr")):
            self.data_symbols[name] = self.blob(struct.pack("<Q", streams + i * 152))
        if native_libc is not None:
            self.native_libc = NativeLibc(self, native_libc, TRAPS, (RETURN - TRAPS) // 8)
        elif dynarmic:
            cpu.mem_write(RETURN, struct.pack("<I", 0xD4000021))  # svc #1: return to host
        else:
            from unicorn import UC_HOOK_INTR

            cpu.hook_add(UC_HOOK_INTR, self.interrupt)

    def alloc(self, size, align=16):
        return self.heap.alloc(size, align)

    def blob(self, data):
        address = self.alloc(len(data))
        self.uc.mem_write(address, data)
        return address

    def read(self, ptr, size):
        if size > HEAP_SIZE:
            raise RuntimeError("oversized guest read")
        return bytes(self.uc.mem_read(ptr, size)) if size else b""

    def cstr(self, ptr, limit=None):
        data = bytearray()
        bound = min(limit, HEAP_SIZE) if limit is not None else 1 << 20
        while len(data) < bound:
            chunk = self.read(ptr, min(256, PAGE - ptr % PAGE, bound - len(data)))
            part, nul, _ = chunk.partition(b"\0")
            data.extend(part)
            if nul:
                return bytes(data)
            ptr += len(chunk)
        if limit == len(data):
            return bytes(data)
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
            if self.native_libc:
                self.native_libc.bind(address, name)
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
        # Keep the faulting thread and its native stack intact. Only retry
        # explicitly unhandled calls, never a crash or an accepted callback.
        while True:
            try:
                result = self.dispatch(name, *args)
                break
            except MissingAdapter as error:
                if self.on_missing is None or not self.on_missing(self, error):
                    raise
        cpu.reg_write(UC_ARM64_REG_X0, result & MASK)

    def tail_call(self, address, *args):
        """Tail-call a guest function from a void JNI trap, retaining the guest LR."""
        if not address or not 1 <= len(args) <= 8:
            raise ValueError("invalid guest tail call")
        for i, arg in enumerate(args[1:], 1):
            self.uc.reg_write(UC_ARM64_REG_X0 + i, arg)
        self.uc.reg_write(UC_ARM64_REG_PC, address)
        # interrupt() writes the dispatch result into X0.
        return args[0]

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
        except (*arm64.errors, KeyError, ValueError) as exc:
            pc = cpu.reg_read(UC_ARM64_REG_PC)
            lr = cpu.reg_read(UC_ARM64_REG_LR)
            raise RuntimeError(f"{label} @ {address:#x}: {exc} (pc={pc:#x}, lr={lr:#x})") from exc
        return cpu.reg_read(UC_ARM64_REG_X0)

    @property
    def thread(self):
        return self.scheduler.current.tid

    def resume(self, address):
        self.scheduler.run(address)

    def resume_worker(self):
        self.scheduler.run()

    def varargs(self, va):
        return VarArgs(self, va)

    def first_vararg(self, va):
        return next(self.varargs(va))

    def format_args(self, fmt, args):
        # Only bounded conversions. Never pass guest formats to the host CRT.
        result = bytearray()
        pos = 0
        for match in re.finditer(
            rb"%([-+0 #]*[0-9]{0,3}(?:\.(?:[0-9]{1,3}|\*))?)(ll|l|z)?([%diuxXcpsfgGeE])", fmt
        ):
            literal = fmt[pos : match.start()]
            if b"%" in literal:
                raise RuntimeError(f"unsupported printf format {fmt!r}")
            result.extend(literal)
            flags, length, kind = match.groups()
            pos = match.end()
            if kind == b"%":
                result.extend(b"%")
                continue
            if flags.endswith(b".*"):
                precision = next(args) & 0xFFFFFFFF
                if precision > 999:
                    raise RuntimeError("oversized printf precision")
                flags = flags[:-1] + str(precision).encode()
            if kind in b"fgGeE":
                if not isinstance(args, VarArgs):
                    raise RuntimeError("unsupported direct floating-point printf")
                value = args.double()
            else:
                value = next(args)
            if kind == b"s":
                value = self.cstr(value) if value else b"(null)"
            elif kind == b"p":
                kind, flags = b"x", b"#"
            elif kind not in b"fgGeE":
                width = 64 if length else 32
                value &= (1 << width) - 1
                if kind in (b"d", b"i") and value >= 1 << (width - 1):
                    value -= 1 << width
                if kind == b"c":
                    value &= 255
            result.extend((b"%" + flags + kind) % value)
            if len(result) > 1 << 20:
                raise RuntimeError("oversized formatted output")
        if b"%" in fmt[pos:]:
            raise RuntimeError(f"unsupported printf format {fmt!r}")
        return bytes(result) + fmt[pos:]

    def dispatch(self, name, a, b, c, d):
        write = self.uc.mem_write
        if name == "puts":
            self.logs.append(("stdout", self.text(a)[:512]))
            return 1
        if (
            (name == "write" and a - 1 in self.io.pipes)
            or name in ("poll", "pipe", "epoll_create", "epoll_create1", "epoll_wait", "epoll_ctl")
            or (name == "read" and a in self.io.pipes)
            or (name == "close" and a in self.io.epolls)
        ):
            return self.io.dispatch(name, a, b, c, d)
        if name.startswith(("vm:", "jni:")):
            return self.jni.dispatch(name, a, b, c, d)
        if name.startswith(("ALooper", "AAsset", "AConfiguration", "__android_log")) or name in (
            "fcntl",
        ):
            return self.android(name, a, b, c, d)
        if name.startswith("pthread_") or name == "gettid":
            return self.pthread(name, a, b, c, d)
        if name == "ANativeWindow_fromSurface" and a == self.jni.env and b == self.surface:
            return self.window
        if a == self.window and name.startswith("ANativeWindow_"):
            window = {
                "ANativeWindow_acquire": 0,
                "ANativeWindow_release": 0,
                "ANativeWindow_getWidth": 1280,
                "ANativeWindow_getHeight": 720,
                "ANativeWindow_getFormat": 1,
            }
            if name in window:
                return window[name]
        if name in ("nextafterf", "sincosf", "sinf", "cosf"):
            return self.math(name, a, b, c, d)
        if name in FILE_IMPORTS:
            return self.file_io(name, a, b, c, d)
        if name == "syscall" and a == 178:
            return self.thread
        if name in ("__cxa_atexit", "sigaction", "freelocale"):
            return 0
        if name == "dlerror":
            error = getattr(self, "link_error", 0)
            self.link_error = 0
            return error
        if name == "dlopen" and a:
            self.link_error = self.blob(b"dynamic loading unavailable\0")
            return 0
        if name == "ASensorManager_getInstance":
            if not hasattr(self, "sensor_manager"):
                self.sensor_manager = self.alloc(8)
            return self.sensor_manager
        if name in ("ASensorManager_getDefaultSensor", "ASensorManager_getSensorList"):
            if name.endswith("SensorList"):
                write(b, bytes(8))
            return 0
        if name == "ASensorManager_createEventQueue":
            return self.alloc(8)
        if name in ("usleep", "nanosleep"):
            if name == "usleep":
                duration = a * 1000
            else:
                sec, ns = struct.unpack("<qq", self.read(a, 16))
                duration = sec * 10**9 + ns
            self.scheduler.block("sleep", self.scheduler.now + duration)
            return 0
        if name == "prctl" and a == 15:
            self.scheduler.current.name = self.text(b)[:15]
            return 0
        if name.startswith(("egl", "gl")) and getattr(self, "angle", None):
            return self.angle.dispatch(self, name, a, b, c, d)
        if (
            name == "ANativeWindow_setBuffersGeometry"
            and a == self.window
            and b in (0, 1280)
            and c in (0, 720)
        ):
            return 0
        if name == "dlsym" and a == 0 and getattr(self, "angle", None):
            return self.angle.dispatch(self, "eglGetProcAddress", b, 0, 0, 0)
        if name == "sscanf" and self.cstr(b) == b"%d.%d":
            match = re.match(rb"(\d+)\.(\d+)", self.cstr(a))
            if not match:
                return 0
            for ptr, value in zip((c, d), match.groups()):
                write(ptr, struct.pack("<i", int(value)))
            return 2
        if name in ("atoi", "atol", "atoll"):
            digits = re.match(rb"\s*([+-]?[0-9]+)", self.cstr(a))
            return int(digits[1]) if digits else 0
        if name == "__strlen_chk":
            n = len(self.cstr(a))
            if n >= b:
                raise RuntimeError("strlen_chk: unterminated")
            return n
        if name == "strstr":
            idx = self.cstr(a).find(self.cstr(b))
            return 0 if idx < 0 else a + idx
        if name in ("strcasecmp", "strncasecmp"):
            limit = c if name == "strncasecmp" else None
            x, y = self.cstr(a, limit).lower(), self.cstr(b, limit).lower()
            return (x > y) - (x < y)
        if name in (
            "powf",
            "logf",
            "log2f",
            "expf",
            "floorf",
            "ceilf",
            "sqrtf",
            "atan2f",
            "fmodf",
            "atanf",
            "tanf",
            "acosf",
            "asinf",
            "log10f",
            "exp2f",
            "hypotf",
            "ldexpf",
            "frexpf",
            "modff",
        ):
            regs = self.uc.reg_read(UC_ARM64_REG_S0), self.uc.reg_read(UC_ARM64_REG_S1)
            xy = struct.unpack("<ff", struct.pack("<II", *regs))
            if name == "ldexpf":
                exponent = struct.unpack("<i", struct.pack("<I", a & 0xFFFFFFFF))[0]
                value = math.ldexp(xy[0], exponent)
            elif name == "frexpf":
                value, exponent = math.frexp(xy[0])
                write(a, struct.pack("<i", exponent))
            elif name == "modff":
                value, whole = math.modf(xy[0])
                write(a, struct.pack("<f", whole))
            else:
                value = getattr(math, name[:-1])(
                    *xy[: 2 if name in ("powf", "atan2f", "fmodf", "hypotf") else 1]
                )
            self.uc.reg_write(UC_ARM64_REG_S0, struct.unpack("<I", struct.pack("<f", value))[0])
            return 0
        if name == "wmemchr":
            for i, (value,) in enumerate(struct.iter_unpack("<I", self.read(a, 4 * c))):
                if value == b & 0xFFFFFFFF:
                    return a + 4 * i
            return 0
        if name in ("wmemcpy", "wmemmove"):
            write(a, self.read(b, c * 4))
            return a
        if name == "sched_yield":
            self.uc.emu_stop()
            return 0
        if name == "signal" and 1 <= a <= 64:
            # The guest keeps its own dispositions; never install host handlers.
            old = self.signals.get(a, 0)
            self.signals[a] = b
            return old
        if name in ("strtof", "strtod"):
            parsed = re.match(rb"\s*[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[Ee][+-]?\d+)?", self.cstr(a))
            val = float(parsed[0]) if parsed else 0.0
            if b:
                write(b, struct.pack("<Q", a + (parsed.end() if parsed else 0)))
            if name == "strtof":
                self.uc.reg_write(UC_ARM64_REG_S0, struct.unpack("<I", struct.pack("<f", val))[0])
            else:
                self.uc.reg_write(UC_ARM64_REG_D0, struct.unpack("<Q", struct.pack("<d", val))[0])
            return 0
        if name in (
            "modf",
            "floor",
            "ceil",
            "pow",
            "log",
            "log2",
            "log10",
            "exp",
            "exp2",
            "fmod",
            "sqrt",
            "cos",
            "sin",
            "tan",
            "acos",
            "asin",
            "atan",
            "ldexp",
            "atan2",
            "frexp",
        ):
            regs = self.uc.reg_read(UC_ARM64_REG_D0), self.uc.reg_read(UC_ARM64_REG_D0 + 1)
            xy = struct.unpack("<dd", struct.pack("<QQ", *regs))
            if name in ("floor", "ceil") and (not math.isfinite(xy[0]) or xy[0] == 0):
                return 0  # preserve NaN, infinities and signed zero in D0
            if name == "ldexp":
                value = math.ldexp(xy[0], struct.unpack("<i", struct.pack("<I", a & 0xFFFFFFFF))[0])
            else:
                value = getattr(math, name)(*xy[: 2 if name in ("pow", "fmod", "atan2") else 1])
            if name == "frexp":
                value, exponent = value
                write(a, struct.pack("<i", exponent))
            if name == "modf":
                value, whole = value
                write(a, struct.pack("<d", whole))
            self.uc.reg_write(UC_ARM64_REG_D0, struct.unpack("<Q", struct.pack("<d", value))[0])
            return 0
        if name == "snprintf":
            fmt = self.cstr(c)
            if fmt == b"%f":
                output = (
                    fmt % struct.unpack("<d", struct.pack("<Q", self.uc.reg_read(UC_ARM64_REG_D0)))[0]
                )
            else:
                output = self.format_args(
                    fmt, (self.uc.reg_read(UC_ARM64_REG_X0 + i) for i in range(3, 8))
                )
            if b:
                write(a, output[: b - 1] + b"\0")
            return len(output)
        # Guest streams are unbuffered. Ignore line/full-buffering hints.
        if name == "setvbuf" and c in (0, 1, 2):
            return 0
        if name == "sscanf" and self.cstr(b) in (b"%lf", b"%f"):
            parsed = re.match(rb"\s*[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[Ee][+-]?\d+)?", self.cstr(a))
            if not parsed:
                return 0
            write(c, struct.pack("<d" if self.cstr(b) == b"%lf" else "<f", float(parsed[0])))
            return 1
        if name == "strpbrk":
            charset = set(self.cstr(b))
            return next((a + i for i, ch in enumerate(self.cstr(a)) if ch in charset), 0)
        if name == "socket":
            return self.io.error(100)  # ENETDOWN: guest is always offline
        if name == "gethostname":
            if b < 10:
                return self.io.error(36)
            write(a, b"localhost\0")
            return 0
        if name == "getaddrinfo":
            write(d, bytes(8))
            return 2  # Android EAI_AGAIN, no DNS
        if name == "gethostbyname":
            return 0
        if name == "gai_strerror":
            return self.blob(b"offline\0")
        if name == "syscall" and a == 278:  # arm64 getrandom
            if d & ~3:
                return self.io.error(22)
            n = min(c, 65536)
            write(b, os.urandom(n))
            return n
        if name == "gettimeofday":
            micros = (self.scheduler.now + self.scheduler.epoch) // 1000
            if a:
                write(a, struct.pack("<qq", *divmod(micros, 1000000)))
            if b:
                write(b, bytes(8))
            return 0
        if name in ("setjmp", "_setjmp"):
            # The interrupted PC already points to the return from the ABI shim.
            key = (self.thread, a)
            if key not in self.jumps and len(self.jumps) >= 256:
                raise RuntimeError("guest jump context limit")
            self.jumps[key] = self.uc.context_save()
            return 0
        if name in ("longjmp", "_longjmp"):
            self.uc.context_restore(self.jumps[self.thread, a])
            return (b & 0xFFFFFFFF) or 1
        if name == "tolower":
            return a + 32 if 65 <= a <= 90 else a
        if name == "toupper":
            return a - 32 if 97 <= a <= 122 else a
        if name in ("strtoul", "strtol", "strtoull", "strtoll") and c in (0, 8, 10, 16):
            # Base zero follows C syntax (including legacy leading-zero octal).
            data = self.cstr(a)
            if c == 0:
                digits = data.lstrip()
                if digits.startswith((b"+", b"-")):
                    digits = digits[1:]
                c = 16 if digits.startswith((b"0x", b"0X")) else 8 if digits.startswith(b"0") else 10
            pattern = {
                8: rb"\s*[+-]?[0-7]+",
                10: rb"\s*[+-]?[0-9]+",
                16: rb"\s*[+-]?(?:0[xX])?[0-9a-fA-F]+",
            }[c]
            match = re.match(pattern, data)
            if b:
                write(b, struct.pack("<Q", a + (match.end() if match else 0)))
            return int(match[0], c) if match else 0
        if name == "__strchr_chk":
            value = self.cstr(a, c)
            if len(value) == c:
                raise RuntimeError("unterminated strchr input")
            index = (value + b"\0").find(b & 255)
            return a + index if index >= 0 else 0
        if name == "__vsprintf_chk":
            output = self.format_args(self.cstr(d), self.varargs(self.uc.reg_read(UC_ARM64_REG_X0 + 4)))
            if len(output) >= c:
                raise RuntimeError("vsprintf: buffer too small")
            write(a, output + b"\0")
            return len(output)
        if name == "strcat":
            write(a + len(self.cstr(a)), self.cstr(b) + b"\0")
            return a
        if name == "inet_ntop" and a in (2, 10):
            from ipaddress import ip_address

            data = str(ip_address(self.read(b, 4 if a == 2 else 16))).encode() + b"\0"
            if d < len(data):
                self.io.error(28)
                return 0
            write(c, data)
            return c
        if name == "sscanf" and self.cstr(b) in (b"%ld", b"%lld", b"%d", b"%u"):
            match = re.match(rb"\s*[+-]?\d+", self.cstr(a))
            if not match:
                return 0
            width = 8 if b"l" in self.cstr(b) else 4
            write(c, (int(match[0]) % (1 << (8 * width))).to_bytes(width, "little"))
            return 1
        if name in ("gmtime", "localtime"):
            thread = self.scheduler.current
            if not hasattr(thread, "tm"):
                thread.tm = self.alloc(56)
            return self.dispatch(name + "_r", a, thread.tm, 0, 0)
        if name == "atof":
            return self.dispatch("strtod", a, 0, 0, 0)
        if name == "mbsrtowcs":
            (ptr,) = struct.unpack("<Q", self.read(b, 8))
            try:
                text = self.cstr(ptr).decode("utf8")
            except UnicodeDecodeError:
                return self.io.error(84)
            if not a:
                return len(text)
            part = text[:c]
            done = len(part) < c
            write(a, (part + ("\0" if done else "")).encode("utf-32-le"))
            write(b, struct.pack("<Q", 0 if done else ptr + len(part.encode())))
            return len(part)
        if name == "wcslen":
            for offset in range(0, 1 << 20, 4):
                if self.read(a + offset, 4) == bytes(4):
                    return offset // 4
            raise RuntimeError("unterminated wide string")
        if name in ("iswspace_l", "iswspace", "isspace"):
            return int(a in (9, 10, 11, 12, 13, 32))
        if name in ("iswdigit_l", "isdigit"):
            return int(48 <= a <= 57)
        if name == "towupper_l":
            return a - 32 if 97 <= a <= 122 else a
        if name == "towlower_l":
            return a + 32 if 65 <= a <= 90 else a
        if name in ("wctob", "btowc"):
            return a if a < 128 else -1
        if name.startswith("sem_"):
            return self.scheduler.semaphore(name, a, b, c)
        if name in ("strdup", "strndup"):
            data = self.cstr(a, b if name == "strndup" else None) + b"\0"
            result = self.heap.malloc(len(data))
            write(result, data)
            return result
        if name == "vsprintf":
            output = self.format_args(self.cstr(b), self.varargs(c))
            if len(output) >= self.heap.remaining(a):
                raise RuntimeError("vsprintf: unknown or undersized guest buffer")
            write(a, output + b"\0")
            return len(output)
        if name in ("__strcpy_chk", "__strcat_chk"):
            used = len(self.cstr(a, c)) if name == "__strcat_chk" else 0
            if used >= c:
                raise RuntimeError("checked string: unterminated destination")
            data = self.cstr(b, c - used)
            if used + len(data) >= c:
                raise RuntimeError("checked string: guest buffer too small")
            write(a + used, data + b"\0")
            return a
        if name == "vfprintf" and a in (
            self.data_symbols["__sF"] + 152,
            self.data_symbols["__sF"] + 304,
        ):
            output = self.format_args(self.cstr(b), self.varargs(c))
            stream = "stderr" if a == self.data_symbols["__sF"] + 304 else "stdout"
            if stream == "stderr" and output.startswith(b"terminating due to uncaught exception"):
                failure = "std::bad_function_call" if b"::bad_function_call:" in output else "other"
                raise RuntimeError(f"uncaught guest C++ exception: {failure}")
            self.logs.append((stream, output[:512].decode("utf8", "replace")))
            return len(output)
        if name == "printf":
            output = self.format_args(
                self.cstr(a), (self.uc.reg_read(UC_ARM64_REG_X0 + i) for i in range(1, 8))
            )
            self.logs.append(("stdout", output[:512].decode("utf8", "replace")))
            return len(output)
        if name == "isatty":
            self.io.error(25 if a < 3 or a in self.fds or a in self.file_api.fds else 9)
            return 0
        if name == "getcwd":
            # guest_path resolves relative names from the virtual root.
            if b == 1 or (a and not b):
                self.io.error(34 if b else 22)
                return 0
            if not a:
                a = self.heap.malloc(b or 2)
            write(a, b"/\0")
            return a
        if name == "strlcpy":
            data = self.cstr(b)
            if c:
                write(a, data[: c - 1] + b"\0")
            return len(data)
        if name == "getpid":
            return 1
        if name == "malloc":
            return self.heap.malloc(a)
        if name == "calloc":
            return self.heap.malloc(a * b, clear=True)
        if name == "memalign":
            return self.heap.malloc(b, align=a)
        if name == "realloc":
            return self.heap.realloc(a, b)
        if name == "free":
            self.heap.free(a)
            return 0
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
            ns = self.scheduler.now if a else self.scheduler.now + self.scheduler.epoch
            write(b, struct.pack("<qq", *divmod(ns, 10**9)))
            return 0
        if name == "getauxval":
            return {6: PAGE, 16: 3, 26: 0}.get(a, 0)
        if name == "syscall" and a == 270:
            # The offline unwinder probes its own guest memory. Support one
            # bounded iovec pair only; no OS process or syscall is accessed.
            if b != 1:
                return self.io.error(3)
            source, count, flags = (self.uc.reg_read(UC_ARM64_REG_X0 + i) for i in (4, 5, 6))
            if d != 1 or count != 1 or flags:
                return self.io.error(22)
            try:
                dest, capacity = struct.unpack("<QQ", self.read(c, 16))
                src, length = struct.unpack("<QQ", self.read(source, 16))
                n = min(length, capacity)
                if n > 1 << 20:
                    return self.io.error(22)
                if n:
                    regions = list(self.uc.mem_regions())
                    if not any(
                        lo <= src and src + n <= hi + 1 and mode & UC_PROT_READ
                        for lo, hi, mode in regions
                    ) or not any(
                        lo <= dest and dest + n <= hi + 1 and mode & UC_PROT_WRITE
                        for lo, hi, mode in regions
                    ):
                        return self.io.error(14)
                    write(dest, self.read(src, n))
                return n
            except arm64.errors:
                return self.io.error(14)
        if name == "syscall":
            raise RuntimeError(f"unhandled syscall {a}")
        if name == "__system_property_get":
            write(b, b"\0")
            return 0
        if name == "newlocale":
            return self.alloc(256)
        if name == "uselocale":
            return MASK
        if name in ("mbtowc", "mbrtowc"):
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
            return self.scheduler.current.errno
        if name == "_ZN5tracy11GetProfilerEv" and self.profiler:
            # Inline frame markers still touch counters on the disconnected profiler.
            return self.profiler
        if name in ("putenv", "getenv", "unsetenv"):
            # Guest-only environment. No inheritance from or writes to Windows.
            key, sep, _ = self.cstr(a).partition(b"=")
            if name == "getenv":
                ref = self.environment.get(key)
                return ref + len(key) + 1 if ref and not sep else 0
            if not key or (name == "unsetenv" and sep):
                return self.io.error(22)
            if sep:
                self.environment[key] = a
            else:
                self.environment.pop(key, None)
            values = (*self.environment.values(), 0)
            vector = self.blob(struct.pack(f"<{len(values)}Q", *values))
            write(self.data_symbols["environ"], struct.pack("<Q", vector))
            return 0
        if name in self.overrides:
            return 0
        if name == "getpagesize":
            return PAGE
        if name == "mktime":
            from datetime import datetime, timedelta

            sec, minute, hour, day, month, year = struct.unpack("<6i", self.read(a, 24))
            years, month = divmod(month, 12)
            try:
                moment = datetime(year + 1900 + years, month + 1, 1) + timedelta(
                    days=day - 1, hours=hour, minutes=minute, seconds=sec
                )
            except (ValueError, OverflowError):
                return self.io.error(75)
            # Normalize fields using the same UTC clock as guest localtime_r.
            self.write_tm(a, moment.timetuple())
            return int((moment - datetime(1970, 1, 1)).total_seconds())
        if name in ("localtime_r", "gmtime_r"):
            # Present UTC consistently, without forwarding the Windows CRT's struct tm.
            (seconds,) = struct.unpack("<q", self.read(a, 8))
            self.write_tm(b, time.gmtime(seconds))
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
            now = (self.scheduler.now + self.scheduler.epoch) // 1_000_000_000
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
            write(a, struct.pack("<Q", self.heap.malloc(c, align=b)))
            return 0
        if name == "strerror_r":
            # Minimal C-locale fallback.
            msg = f"errno {a}".encode() + b"\0"
            write(b, msg[:c])
            return 0 if len(msg) <= c else 34
        if (
            name in ("__strncpy_chk2", "__strncpy_chk", "strncpy")
            and c <= 65536
            and (name == "strncpy" or c <= d)
        ):
            write(a, self.cstr(b, c).ljust(c, b"\0"))
            return a
        if name in ("strrchr", "strchr"):
            data = self.cstr(a) + b"\0"
            idx = data.rfind(b & 255) if name == "strrchr" else data.find(b & 255)
            return a + idx if idx >= 0 else 0
        if name == "sysconf":
            return {0x27: PAGE, 0x28: PAGE, 0x60: 1, 0x61: 1}.get(a, -1)
        if name in ("mmap", "munmap", "mprotect", "madvise"):
            return self.mappings.dispatch(name, a, b, c, d)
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
            return len(self.cstr(a, b))
        if name == "strncmp":
            x, y = self.cstr(a, c), self.cstr(b, c)
            return (x > y) - (x < y)
        if name == "memchr":
            idx = self.read(a, c).find(b & 255)
            return a + idx if idx >= 0 else 0
        if name in ("vsnprintf", "__vsnprintf_chk"):
            if name == "__vsnprintf_chk":
                if b > d:
                    raise RuntimeError("vsnprintf: guest buffer too small")
                c, d = self.uc.reg_read(UC_ARM64_REG_X0 + 4), self.uc.reg_read(UC_ARM64_REG_X0 + 5)
            fmt = self.cstr(c)
            output = self.format_args(fmt, self.varargs(d))
            if b:
                write(a, output[: b - 1] + b"\0")
            return len(output)
        if name in ("dl_iterate_phdr", "phdr_next"):
            return self.iterate_phdr(name, a, b)
        if name in ("qsort", "qsort_next"):
            if name == "qsort":
                if b <= 1:
                    return 0
                if b > 4096 or c == 0 or b * c > HEAP_SIZE or self.thread in self.sorts:
                    raise RuntimeError("unsupported qsort size or recursion")
                self.sorts[self.thread] = (
                    self.sort_steps(a, b, c),
                    d,
                    self.uc.reg_read(UC_ARM64_REG_LR),
                )
            steps, compare, link = self.sorts[self.thread]
            try:
                left, right = steps.send(None if name == "qsort" else bool(a & 0x80000000))
            except StopIteration:
                del self.sorts[self.thread]
                self.uc.reg_write(UC_ARM64_REG_LR, link)
                return 0
            self.uc.reg_write(UC_ARM64_REG_LR, self.trap("qsort_next"))
            self.uc.reg_write(UC_ARM64_REG_PC, compare)
            self.uc.reg_write(UC_ARM64_REG_X0 + 1, right)
            return left
        raise MissingAdapter(f"unimplemented import {name}")

    def android(self, name, a, b, c, d):
        write = self.uc.mem_write
        if name in ("__android_log_print", "__android_log_write", "__android_log_vprint"):
            text = self.text(c)
            if name == "__android_log_print" and text.strip() == "%s" and d:
                text = self.text(d)
            self.logs.append((self.text(b), text))
            return 1
        if name in ("ALooper_forThread", "ALooper_prepare"):
            if self.thread not in self.loopers:
                self.loopers[self.thread] = self.alloc(8)
            return self.loopers[self.thread]
        if name == "ALooper_acquire":
            return 0
        if name == "ALooper_addFd":
            callback = self.uc.reg_read(UC_ARM64_REG_X0 + 4)
            data = self.uc.reg_read(UC_ARM64_REG_X0 + 5)
            self.fd_sources[a, b] = (c, d, callback, data)
            return 1
        if name == "ALooper_pollOnce":
            for (loop, fd), (ident, events, callback, data) in self.fd_sources.items():
                if loop != self.loopers[self.thread] or not self.io.pipes.get(fd) or not events & 1:
                    continue
                if callback:
                    raise RuntimeError("ALooper callback dispatch not implemented")
                if b:
                    write(b, struct.pack("<i", fd))
                if c:
                    write(c, struct.pack("<i", 1))
                if d:
                    write(d, struct.pack("<Q", data))
                return ident
            # An empty poll on the app thread is the boundary for the next host event.
            if self.thread == 2 and self.scheduler.threads[1].wait == ("host", 0):
                self.scheduler.pause = True
                self.uc.emu_stop()
            return -3  # ALOOPER_POLL_TIMEOUT
        if name == "AAssetManager_fromJava":
            return self.jni.assets
        if name == "fcntl":
            return 0
        if name == "AConfiguration_new":
            return self.alloc(256)
        if name == "AConfiguration_fromAssetManager":
            return 0
        if name in ("AConfiguration_getLanguage", "AConfiguration_getCountry"):
            write(b, b"zh" if name.endswith("Language") else b"CN")
            return 0
        if name == "AAssetManager_openDir" and a == self.jni.assets:
            folder = self.text(b)
            try:
                path = asset_path(folder) if folder else PurePosixPath(".")
                names = sorted(key.name for key, _ in self.assets.tree(path) if len(key.parts) == 1)
            except OSError:
                return 0
            ref = self.alloc(8)
            self.asset_dirs[ref] = (names, 0)
            return ref
        if name == "AAssetDir_getNextFileName":
            names, i = self.asset_dirs[a]
            if i >= len(names):
                return 0
            self.asset_dirs[a] = (names, i + 1)
            return self.blob(names[i].encode() + b"\0")
        if name == "AAssetDir_rewind":
            self.asset_dirs[a] = (self.asset_dirs[a][0], 0)
            return 0
        if name == "AAssetDir_close":
            del self.asset_dirs[a]
            return 0
        if name == "AAssetManager_open" and a == self.jni.assets:
            path = "assets/" + self.text(b)
            try:
                source = self.assets.lookup(asset_path(self.text(b)))
            except OSError:
                source = None
            if source is None:
                self.asset_reads.append((path, None))
                return 0
            self.asset_reads.append((path, source.size))
            if source.size > HEAP_SIZE:
                raise RuntimeError(f"oversized asset: {path}")
            ref = self.alloc(8)
            with source.open() as stream:
                self.files[ref] = (stream.read(source.size), 0)
            return ref
        if name in ("AAsset_seek64", "AAsset_seek"):
            data, pos = self.files[a]
            if c not in (0, 1, 2):
                return -1
            offset = b - (1 << 64) if b >> 63 else b
            target = (0, pos, len(data))[c] + offset
            if not 0 <= target <= len(data):
                return -1
            self.files[a] = (data, target)
            return target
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
        raise MissingAdapter(f"unimplemented import {name}")

    def pthread(self, name, a, b, c, d):
        write = self.uc.mem_write
        if name in (
            "pthread_mutex_init",
            "pthread_mutex_destroy",
            "pthread_cond_init",
        ):
            return 0
        if name in ("gettid", "pthread_self"):
            return self.thread
        sched = self.scheduler
        if name == "pthread_detach" and a in sched.threads:
            sched.threads[a].detached = True
            return 0
        if name == "pthread_equal":
            return int(a == b)
        if name == "pthread_gettid_np" and a in sched.threads:
            return a
        if name == "pthread_create":
            tid = sched.spawn(c, d)
            write(a, struct.pack("<Q", tid))
            return 0
        if name in ("pthread_mutex_lock", "pthread_mutex_trylock"):
            return sched.lock(a, name.endswith("trylock"))
        if name == "pthread_mutex_unlock":
            return sched.unlock(a)
        if name == "pthread_cond_timedwait":
            sec, ns = struct.unpack("<qq", self.read(c, 16))
            deadline = sec * 10**9 + ns
            sched.current.deadline = deadline - sched.epoch if deadline > sched.epoch else deadline
            return sched.wait_condition(a, b)
        if name == "pthread_cond_wait":
            return sched.wait_condition(a, b)
        if name in ("pthread_cond_signal", "pthread_cond_broadcast"):
            sched.wake("cond", a, name.endswith("broadcast"))
            return 0
        if name in (
            "pthread_cond_destroy",
            "pthread_mutexattr_init",
            "pthread_mutexattr_destroy",
            "pthread_mutexattr_settype",
        ):
            return 0
        if name == "pthread_once_done" and self.scheduler.current.once_returns:
            self.uc.reg_write(UC_ARM64_REG_LR, self.scheduler.current.once_returns.pop())
            return 0
        if name == "pthread_once":
            if self.read(a, 4) == bytes(4):
                write(a, struct.pack("<I", 2))
                # The guest initializer returns void. Restore the caller's LR and return 0.
                self.scheduler.current.once_returns.append(self.uc.reg_read(UC_ARM64_REG_LR))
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
        raise MissingAdapter(f"unimplemented import {name}")

    @property
    def assets(self):
        if self.asset_provider is None:
            self.asset_provider = ApkAssets(self.apk)
        return self.asset_provider

    def write_tm(self, ptr, t):
        if not hasattr(self, "utc_label"):
            self.utc_label = self.blob(b"UTC\0")
        self.uc.mem_write(
            ptr,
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
                self.utc_label,
            ),
        )

    def file_io(self, name, a, b, c, d):
        # CPU and entropy devices are distinct from user-customizable app storage.
        if name in ("open", "__open_2") and b & 3 == 0:
            path = self.text(a)
            data = virtual_cpu_file(path)
            if data is not None or path == "/dev/urandom":
                fd = next((i for i in range(5000, 10000) if i not in self.fds), None)
                if fd is None:
                    return self.io.error(24)
                # None denotes the entropy device, distinct from EOF (b"").
                self.fds[fd] = data
                return fd
        # CPython checks st_dev/st_ino before reusing the open entropy fd.
        if (name == "fstat" and a in self.fds and self.fds[a] is None) or (
            name == "stat" and self.text(a) == "/dev/urandom"
        ):
            self.uc.mem_write(b, urandom_stat())
            return 0
        if name in ("read", "__read_chk") and a in self.fds:
            if name == "__read_chk" and c > d:
                raise RuntimeError("__read_chk: guest buffer too small")
            if self.fds[a] is None:
                data = os.urandom(min(c, 65536))
            else:
                data, self.fds[a] = self.fds[a][:c], self.fds[a][c:]
            if data:
                self.uc.mem_write(b, data)
            return len(data)
        if name == "close" and a in self.fds:
            self.fds.pop(a, None)
            return 0
        return self.file_api.dispatch(name, a, b, c, d)

    def iterate_phdr(self, name, a, b):
        # bionic link.h: report only mapped guest DSOs, never host libraries.
        if name == "dl_iterate_phdr":
            if not self.phdrs:
                entries = []
                for base, soname in self.images:
                    header = self.read(base, 64)
                    offset = struct.unpack_from("<Q", header, 32)[0]
                    stride, count = struct.unpack_from("<HH", header, 54)
                    if header[:4] != b"\x7fELF" or stride != 56 or offset + count * stride > 1 << 20:
                        raise RuntimeError("unsupported guest program headers")
                    label = self.blob(soname.encode() + b"\0")
                    entries.append(
                        self.blob(
                            struct.pack(
                                "<QQQH6x4Q", base, label, base + offset, count, len(self.images), 0, 0, 0
                            )
                        )
                    )
                self.phdrs = entries
            if self.thread in self.phdr_iters:
                raise RuntimeError("nested dl_iterate_phdr")
            index, callback, opaque, link = 0, a, b, self.uc.reg_read(UC_ARM64_REG_LR)
            a = 0
        else:
            index, callback, opaque, link = self.phdr_iters.pop(self.thread)
        if a & 0xFFFFFFFF or index >= len(self.phdrs):
            self.uc.reg_write(UC_ARM64_REG_LR, link)
            return a
        self.phdr_iters[self.thread] = index + 1, callback, opaque, link
        self.uc.reg_write(UC_ARM64_REG_LR, self.trap("phdr_next"))
        return self.tail_call(callback, self.phdrs[index], 64, opaque)

    def sort_steps(self, base, count, size):
        # Binary insertion sort. Run the guest comparator on its own thread,
        # returning via qsort_next rather than recursively entering Unicorn.
        for i in range(1, count):
            low, high = 0, i
            item = base + i * size
            while low < high:
                mid = (low + high) // 2
                if (yield item, base + mid * size):
                    high = mid
                else:
                    low = mid + 1
            if low < i:
                dest = base + low * size
                value = self.read(item, size)
                self.uc.mem_write(dest + size, self.read(dest, item - dest))
                self.uc.mem_write(dest, value)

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
        raise MissingAdapter(f"unimplemented import {name}")
