"""Win64 JIT tests. No Unicorn imports required for the Dynarmic-only suite."""

import os
import struct
import unittest

from .arm64 import (
    UC_ARM64_REG_D0,
    UC_ARM64_REG_SP,
    UC_ARM64_REG_TPIDR_EL0,
    UC_ARM64_REG_X0,
    UC_PROT_EXEC,
    UC_PROT_READ,
    UC_PROT_WRITE,
)
from .checkpoint import Checkpoint
from .native import render
from .run import run
from .runtime import RETURN, Host

DLL = os.getenv("NL_DYNARMIC")
CODE = 0x800000
DATA = 0x900000
RW = UC_PROT_READ | UC_PROT_WRITE
RX = UC_PROT_READ | UC_PROT_EXEC


class Options(unittest.TestCase):
    def test_rejects_incompatible_cpu_options_before_loading_apk(self):
        for flags in ({"fast": True}, {"native_libc": "unused"}):
            with self.assertRaisesRegex(ValueError, "--dynarmic"):
                run("not-used", "engine", dynarmic="unused", **flags)
        with self.assertRaisesRegex(ValueError, "--jit-cache"):
            run("not-used", "engine", jit_cache="unused")


@unittest.skipUnless(DLL, "set NL_DYNARMIC to the Win64 A64 bridge")
class DynarmicTest(unittest.TestCase):
    def setUp(self):
        self.host = Host(dynarmic=DLL)
        self.cpu = self.host.uc
        self.addCleanup(self.cpu.close)
        self.cpu.mem_map(CODE, 4096, RX)

    def code(self, *words):
        self.cpu.mem_write(CODE, struct.pack(f"<{len(words)}I", *words))

    def test_instruction_cache_and_slice_budget(self):
        self.code(0xD2800540, 0xD65F03C0)  # mov x0,#42; ret
        self.assertEqual(self.host.call("first", CODE), 42)
        self.code(0xD28000E0, 0xD65F03C0)
        self.assertEqual(self.host.call("second", CODE), 7)
        self.code(0x91000400, 0x17FFFFFF)  # add x0,x0,#1; b -4
        self.cpu.reg_write(UC_ARM64_REG_X0, 0)
        self.cpu.emu_start(CODE, RETURN, count=100)
        self.assertTrue(0 < self.cpu.reg_read(UC_ARM64_REG_X0) <= 55)

    def test_page_table_and_high_memory_do_not_alias(self):
        self.code(0xF9400000, 0xD65F03C0)  # ldr x0,[x0]; ret
        for base, value in ((DATA, 42), (DATA + (1 << 36), 99)):
            self.cpu.mem_map(base, 4096, RW)
            self.cpu.mem_map(base + 4096, 4096, RW)
            self.cpu.mem_write(base + 4092, struct.pack("<Q", value))
            self.assertEqual(self.host.call("load", CODE, base + 4092), value)
        self.assertEqual(self.host.call("load", CODE, DATA + 4092), 42)
        self.cpu.mem_unmap(DATA + 4096, 4096)
        with self.assertRaisesRegex(RuntimeError, "read"):
            self.host.call("unmapped", CODE, DATA + 4092)

    def test_protection_and_invalid_access_stop_the_guest(self):
        self.cpu.mem_map(DATA, 8192, RW)
        self.code(0xF9000001, 0xD65F03C0)  # str x1,[x0]; ret
        self.host.call("store", CODE, DATA, 11)
        self.cpu.mem_protect(DATA, 4096, UC_PROT_READ)
        with self.assertRaisesRegex(RuntimeError, "write"):
            self.host.call("readonly", CODE, DATA, 99)
        self.assertEqual(self.host.read(DATA, 8), struct.pack("<Q", 11))
        self.host.call("adjacent", CODE, DATA + 4096, 22)
        self.assertEqual(self.host.read(DATA + 4096, 8), struct.pack("<Q", 22))

    def test_preserves_tls_and_vector_state(self):
        self.code(0xD53BD040, 0xD65F03C0)  # mrs x0,tpidr_el0; ret
        for reg in (UC_ARM64_REG_TPIDR_EL0, UC_ARM64_REG_D0, UC_ARM64_REG_SP):
            self.cpu.reg_write(reg, 0x100000123)
        saved = self.cpu.context_save()
        for reg in (UC_ARM64_REG_TPIDR_EL0, UC_ARM64_REG_D0, UC_ARM64_REG_SP):
            self.cpu.reg_write(reg, 42)
        self.cpu.context_restore(saved)
        self.assertEqual(self.cpu.reg_read(UC_ARM64_REG_SP), 0x100000123)
        self.assertEqual(self.host.call("mrs", CODE), 0x100000123)
        self.assertEqual(self.cpu.reg_read(UC_ARM64_REG_D0), 0x100000123)

    def test_native_and_python_dispatch_and_restore(self):
        h = self.host
        p = h.call("malloc", h.trap("malloc"), 64)
        self.assertEqual(h.heap.remaining(p), 64)
        h.uc.mem_write(p, b"test\0")
        self.assertEqual(h.call("tid", h.trap("gettid")), 1)
        saved = Checkpoint(h)
        self.assertEqual(h.call("len", h.trap("strlen"), p), 4)
        self.assertEqual(h.native_libc.counts()["strlen"], 1)
        h.call("free", h.trap("free"), p)
        saved.restore()
        self.assertEqual(h.heap.remaining(p), 64)
        self.assertEqual(h.call("len", h.trap("strlen"), p), 4)
        with self.assertRaisesRegex(RuntimeError, "invalid guest free"):
            h.call("invalid", h.trap("free"), 123)

    @unittest.skipUnless(os.getenv("NL_SMOKE_APK"), "set NL_SMOKE_APK")
    def test_software_frame(self):
        pixels = render(os.environ["NL_SMOKE_APK"], dynarmic=DLL)
        self.assertEqual(len(pixels), 320 * 180 * 4)
        self.assertEqual(pixels[-4:], bytes([255, 255, 100, 255]))

    @unittest.skipUnless(os.getenv("NL_ENGINE_APK") and os.getenv("NL_ANGLE"), "set engine and ANGLE")
    def test_engine_frame(self):
        r = run(
            os.environ["NL_ENGINE_APK"], "engine", dynarmic=DLL, angle=os.environ["NL_ANGLE"], ticks=32
        )
        self.assertEqual(r.get("paused"), "tick target reached", r.get("blocked"))
        self.assertEqual(r["cpu_backend"], "dynarmic")
        self.assertTrue(r["nativeGetGameSemVerString"])
        self.assertGreater(r["jit"]["baseline_blocks"], 0)
        self.assertGreater(r["graphics"]["draws"], 0)
        self.assertFalse(r["graphics"]["uniform"])
