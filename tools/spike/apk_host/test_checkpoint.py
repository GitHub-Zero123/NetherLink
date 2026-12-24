"""Fast checkpoint tests plus an opt-in real frame comparison."""

import hashlib
import os
import struct
import unittest
from io import BytesIO
from zipfile import ZIP_DEFLATED, ZipFile

from unicorn.arm64_const import UC_ARM64_REG_X0

from .assets import install
from .checkpoint import Checkpoint, RecordedAngle
from .heap import INITIAL
from .memory_volume import MemoryVolume
from .run import TRACY, _bootstrap, advance, run
from .runtime import Host
from .vfs import OpenMode
from .warm import trial


def park(host):
    host.call("park", host.trap("gettid"))


class CheckpointTests(unittest.TestCase):
    def test_repeat_restores_cpu_heap_threads_and_open_descriptors(self):
        data = BytesIO()
        with ZipFile(data, "w", ZIP_DEFLATED) as apk:
            apk.writestr("assets/sample", b"abcdef")
        with ZipFile(data) as archive:
            h = Host()
            h.apk = archive
            self.addCleanup(h.file_api.close_all)
            path = "/data/files/test"
            install(h.fs, h.assets, "sample", path, False)
            fd = h.file_api.open(path, OpenMode(write=True))
            self.assertEqual(h.file_api.fd(fd).read(2), b"ab")
            p = h.heap.malloc(16)
            h.uc.mem_write(p, b"before")
            h.scheduler.spawn(h.trap("gettid"), 0)
            h.scheduler.threads[2].wait = ("sem", p)
            park(h)
            top = h.heap.top
            snapshot = Checkpoint(h)
            for _ in range(2):
                h.jni.ticks = 9
                h.file_api.fd(fd).write(b"xx")
                h.file_api.close_all()
                h.fs.remove(path)
                h.scheduler.wake("sem", p)
                h.scheduler.spawn(h.trap("gettid"), 0)
                h.heap.free(p)
                h.alloc(INITIAL)
                h.uc.mem_write(p, b"after!")
                h.uc.reg_write(UC_ARM64_REG_X0, 42)
                snapshot.restore()
                self.assertEqual(h.uc.reg_read(UC_ARM64_REG_X0), 1)
                self.assertEqual(h.read(p, 6), b"before")
                self.assertEqual(h.heap.top, top)
                self.assertEqual(h.heap.remaining(p), 16)
                self.assertEqual(h.jni.ticks, 0)
                self.assertEqual(len(h.scheduler.threads), 2)
                self.assertEqual(h.scheduler.threads[2].wait, ("sem", p))
                self.assertIs(h.scheduler.current, h.scheduler.threads[1])
                self.assertIs(h.scheduler.host, h)
                self.assertEqual(h.file_api.fd(fd).read(2), b"cd")
                self.assertEqual(h.fs.space(path).available, 512 << 20)

    def test_rejects_nonisolated_and_busy_state(self):
        class BusinessVolume(MemoryVolume):
            pass

        h = Host()
        with self.assertRaisesRegex(RuntimeError, "idle"):
            Checkpoint(h)
        park(h)
        h.fs.mount("/business", BusinessVolume())
        with self.assertRaisesRegex(ValueError, "isolated"):
            Checkpoint(h)

    def test_fast_requires_accelerator(self):
        with self.assertRaisesRegex(ValueError, "--native-libc"):
            run("not-used", "engine", fast=True)

    @unittest.skipUnless(os.getenv("NL_NATIVE_LIBC"), "requires Win64 DLL")
    def test_native_budget_stops_long_running_code_and_restores_counts(self):
        h = Host(native_libc=os.environ["NL_NATIVE_LIBC"])
        self.addCleanup(h.native_libc.close)
        if not hasattr(h.native_libc.lib, "nl_libc_attach_budget"):
            self.skipTest("old Win64 DLL")
        h.native_libc.enable_block_budget()
        park(h)
        snapshot = Checkpoint(h)
        for _ in range(2):
            p = h.blob(b"test\0")
            self.assertEqual(h.call("strlen", h.trap("strlen"), p), 4)
            self.assertEqual(h.native_libc.counts()["strlen"], 1)
            # add x0, x0, #1; b -4. A timeout guards against a broken hook.
            address = h.trap("loop")
            h.uc.mem_write(address, struct.pack("<II", 0x91000400, 0x17FFFFFF))
            h.native_libc.budget.value = 100
            h.uc.emu_start(address, address + 8, timeout=1_000_000)
            self.assertEqual(h.uc.reg_read(UC_ARM64_REG_X0), 54)
            snapshot.restore()
            self.assertNotIn("strlen", h.traps)
            self.assertIs(h.scheduler.block_budget, h.native_libc.budget)

    @unittest.skipUnless(os.getenv("NL_WARM_PROBE"), "opt into real ANGLE replay")
    def test_same_window_as_uninterrupted_guest(self):
        with ZipFile(os.environ["NL_ENGINE_APK"]) as apk:
            graphics = RecordedAngle(os.environ["NL_ANGLE"])
            self.addCleanup(graphics.close)
            h = Host(TRACY, native_libc=os.getenv("NL_NATIVE_LIBC"))
            self.addCleanup(h.file_api.close_all)
            if h.native_libc:
                self.addCleanup(h.native_libc.close)
                h.native_libc.enable_block_budget()
            report = _bootstrap(h, apk, "engine", True, True, graphics, 25)
            self.assertEqual(report.get("paused"), "tick target reached", report.get("blocked"))
            checkpoint = Checkpoint(h)
            for _ in range(256):
                if h.jni.ticks >= 32:
                    break
                advance(h)
            self.assertEqual(h.jni.ticks, 32)
            expected = hashlib.sha256(graphics.frame).hexdigest()
            counts = graphics.info.copy()
            for _ in range(2):
                result = trial(checkpoint, 7)
                self.assertNotIn("blocked", result)
                self.assertEqual(result["ticks"], 32)
                self.assertEqual(result["frame_sha256"], expected)
                self.assertEqual(graphics.info, counts)
