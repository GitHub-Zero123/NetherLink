"""Unit tests plus opt-in integration tests for trusted local APKs."""

import json
import os
import struct
import sys
import unittest
from io import BytesIO
from pathlib import Path as HostPath
from zipfile import ZipFile

# Keep direct invocation from the repository root working as well as package imports.
if not __package__:
    sys.path.insert(0, str(HostPath(__file__).resolve().parents[1]))
    __package__ = "apk_host"

from .assets import install
from .heap import BASE as HEAP
from .heap import INITIAL as HEAP_SIZE
from .java_security import Verifier
from .loader import load
from .native import render
from .package_info import package_hash, signature_hash
from .run import run
from .runtime import Host


class HostTest(unittest.TestCase):
    def test_guest_calls_jni_through_table(self):
        host = Host()
        env = host.jni.env
        (table,) = struct.unpack("<Q", host.read(env, 8))
        (fn,) = struct.unpack("<Q", host.read(table + 167 * 8, 8))
        ref = host.call("NewStringUTF", fn, env, host.blob(b"arm64\0"))
        self.assertEqual(host.jni.strings[ref], "arm64")
        self.assertEqual(host.calls["jni:167"], 1)

    def test_retry_does_not_reenter_guest(self):
        for dll in [None] + ([os.environ["NL_NATIVE_LIBC"]] if os.getenv("NL_NATIVE_LIBC") else []):
            with self.subTest(native=bool(dll)):
                self._check_retry(dll)

    def _check_retry(self, dll):
        from unicorn.arm64_const import (
            UC_ARM64_REG_LR,
            UC_ARM64_REG_PC,
            UC_ARM64_REG_SP,
        )

        host = Host(native_libc=dll)
        if host.native_libc:
            self.addCleanup(host.native_libc.close)
        saved = []

        def context():
            return (
                host.thread,
                *(host.uc.reg_read(k) for k in (UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_LR)),
            )

        def retry(current, error):
            self.assertIs(current, host)
            self.assertIn("missing", str(error))
            saved.append(context())

            def dispatch(name, a, b, c, d):
                self.assertEqual(context(), saved[0])
                self.assertEqual((name, a, b, c, d), ("missing", 1, 2, 3, 4))
                return 42

            current.dispatch = dispatch
            return True

        host.on_missing = retry
        self.assertEqual(host.call("custom", host.trap("missing"), 1, 2, 3, 4), 42)
        self.assertEqual(len(saved), 1)
        self.assertEqual(host.calls["missing"], 1)

    def test_retry_declined_and_unrelated_errors_not_retried(self):
        host = Host()
        errors = []
        host.on_missing = lambda h, e: errors.append(str(e))
        with self.assertRaisesRegex(RuntimeError, "unimplemented import"):
            host.call("custom", host.trap("missing"))
        with self.assertRaisesRegex(RuntimeError, "buffer too small"):
            host.call("copy", host.trap("__memcpy_chk"), 0, 0, 3, 2)
        self.assertEqual(errors, ["unimplemented import missing"])

    def test_missing_import_does_not_return_zero(self):
        host = Host()
        with self.assertRaisesRegex(RuntimeError, "unimplemented import missing"):
            host.call("unknown", host.trap("missing"))

    def test_overload_requires_matching_signature(self):
        host = Host()
        jni = host.jni
        clazz = jni.clazz("com/mojang/minecraftpe/MainActivity")
        name = host.blob(b"getDisplayWidth\0")
        for signature in (b"()I\0", b"(I)I\0"):
            method = host.call(
                "GetMethodID", host.trap("jni:33"), jni.env, clazz, name, host.blob(signature)
            )
            args = (jni.env, jni.activity, method, 0)
            if signature == b"()I\0":
                self.assertEqual(host.call("int", host.trap("jni:50"), *args), 1280)
            else:
                with self.assertRaisesRegex(RuntimeError, "unimplemented Java call"):
                    host.call("int", host.trap("jni:50"), *args)

    def test_asset_cursor_and_no_host_file_fallback(self):
        apk = BytesIO()
        with ZipFile(apk, "w") as z:
            z.writestr("assets/test", b"abc")
        h = Host()
        h.apk = ZipFile(apk)
        self.addCleanup(h.apk.close)

        def guest(symbol, *args):
            return h.call(symbol, h.trap(symbol), *args)

        self.assertEqual(guest("AAssetManager_open", h.jni.assets, h.blob(b"../README.md\0"), 2), 0)
        file = guest("AAssetManager_open", h.jni.assets, h.blob(b"test\0"), 2)
        buffer = h.alloc(3)
        self.assertEqual(guest("AAsset_read", file, buffer, 2), 2)
        self.assertEqual(guest("AAsset_read", file, buffer + 2, 2), 1)
        self.assertEqual(h.read(buffer, 3), b"abc")
        self.assertEqual(guest("AAsset_seek64", file, -2, 2), 1)
        self.assertEqual(guest("AAsset_seek64", file, 5, 1), (1 << 64) - 1)
        self.assertEqual(guest("AAsset_read", file, buffer, 3), 2)
        self.assertEqual(h.read(buffer, 2), b"bc")
        guest("AAsset_close", file)
        self.assertNotIn(file, h.files)

    def test_guest_python_can_validate_and_reopen_urandom(self):
        from unittest.mock import patch

        h = Host()
        path = h.blob(b"/dev/urandom\0")
        buf = h.alloc(2500)
        fd = h.file_io("__open_2", path, 0x80000, 0, 0)
        second = h.file_io("open", path, 0, 0, 0)
        self.assertNotEqual(fd, second)
        self.assertEqual(h.file_io("stat", path, buf, 0, 0), 0)
        metadata = h.read(buf, 128)
        self.assertEqual(struct.unpack_from("<I", metadata, 16)[0], 0o020666)
        self.assertEqual(struct.unpack_from("<Q", metadata, 32)[0], 0x109)
        for number in (fd, second):
            h.uc.mem_write(buf, bytes(128))
            self.assertEqual(h.file_io("fstat", number, buf, 0, 0), 0)
            self.assertEqual(h.read(buf, 128), metadata)
            with patch("os.urandom", return_value=b"Z" * 2500) as entropy:
                self.assertEqual(h.file_io("read", number, buf, 2500, 0), 2500)
                entropy.assert_called_once_with(2500)
                self.assertEqual(h.read(buf, 2500), b"Z" * 2500)
            self.assertEqual(h.file_io("close", number, 0, 0, 0), 0)
            self.assertEqual(h.file_io("fstat", number, buf, 0, 0), -1)
            self.assertEqual(h.file_io("read", number, buf, 1, 0), -1)

    def test_strtol_detects_base_and_sets_guest_endptr(self):
        h = Host()
        end = h.alloc(8)
        for text, value, used in [
            (b"0", 0, 1),
            (b"  +0179", 15, 6),
            (b"-0x1f!", -31, 5),
            (b"54x", 54, 2),
            (b" +", 0, 0),
        ]:
            p = h.blob(text + b"\0")
            self.assertEqual(h.dispatch("strtol", p, end, 0, 0), value)
            self.assertEqual(h.read(end, 8), struct.pack("<Q", p + used))

    def test_world_loading_integer_and_null_string_adapters(self):
        h = Host()
        text = h.blob(b" -4294967297tail\0")
        self.assertEqual(h.dispatch("atoll", text, 0, 0, 0), -4294967297)
        self.assertEqual(h.jni.dispatch("jni:167", h.jni.env, 0, 0, 0), 0)

    def test_utc_mktime_normalizes_fields(self):
        h = Host()
        tm = h.blob(struct.pack("<9i20x", 0, 0, 24, 31, 11, 69, -1, -1, -1))
        self.assertEqual(h.dispatch("mktime", tm, 0, 0, 0), 0)
        self.assertEqual(struct.unpack("<9i", h.read(tm, 36)), (0, 0, 0, 1, 0, 70, 4, 0, 0))
        other = h.alloc(56)
        h.dispatch("localtime_r", h.blob(bytes(8)), other, 0, 0)
        self.assertEqual(h.read(tm, 56), h.read(other, 56))

    def test_environment_is_private_and_updates_environ(self):
        h = Host()
        key = h.blob(b"PATH\0")
        self.assertEqual(h.dispatch("getenv", key, 0, 0, 0), 0)
        value = h.blob(b"PATH=/guest\0")
        self.assertEqual(h.dispatch("putenv", value, 0, 0, 0), 0)
        self.assertEqual(h.text(h.dispatch("getenv", key, 0, 0, 0)), "/guest")
        env = struct.unpack("<Q", h.read(h.data_symbols["environ"], 8))[0]
        self.assertEqual(h.read(env, 16), struct.pack("<QQ", value, 0))
        self.assertEqual(h.dispatch("unsetenv", key, 0, 0, 0), 0)
        self.assertEqual(h.dispatch("getenv", key, 0, 0, 0), 0)

    def test_guest_cwd_and_bounded_copy(self):
        h = Host()
        buf = h.blob(b"xxxxx")
        self.assertEqual(h.dispatch("getcwd", buf, 1, 0, 0), 0)
        self.assertEqual(h.dispatch("getcwd", buf, 2, 0, 0), buf)
        self.assertEqual(h.read(buf, 3), b"/\0x")
        cwd = h.dispatch("getcwd", 0, 0, 0, 0)
        self.assertEqual(h.text(cwd), "/")
        h.heap.free(cwd)
        src = h.blob(b"longer\0")
        self.assertEqual(h.dispatch("strlcpy", buf, src, 4, 0), 6)
        self.assertEqual(h.read(buf, 5), b"lon\0x")
        self.assertEqual(h.dispatch("strlcpy", 0, src, 0, 0), 6)

    def test_data_mount_is_copy_on_write_and_confined(self):
        raw = BytesIO()
        with ZipFile(raw, "w") as z:
            z.writestr("assets/tree/item", "hello")
            z.writestr("assets/tree-other/item", "other")
        with ZipFile(raw) as z:
            h = Host()
            h.apk = z
            self.assertEqual(install(h.fs, h.assets, "tree", "/data/files/tree", True), 1)
            self.assertEqual(h.fs.listdir("/data/files/tree"), ["item"])
            with self.assertRaises(OSError):
                install(h.fs, h.assets, "tree", "/data/files/../other", True)
            name = "/data/files/tree/item"
            metadata = h.fs.stat(name)
            self.assertEqual(metadata.size, 5)
            path = h.blob(name.encode() + b"\0")
            before = h.fs.space(name).available
            fd = h.file_io("open", path, 0, 0, 0)
            buf = h.alloc(16)
            self.assertEqual(h.file_io("read", fd, buf, 16, 0), 5)
            self.assertEqual(h.read(buf, 5), b"hello")
            h.file_io("close", fd, 0, 0, 0)
            fd = h.file_io("open", path, 2, 0, 0)
            self.assertEqual(h.fs.space(name).available, before)
            self.assertEqual(h.dispatch("write", fd, h.blob(b"Y"), 1, 0), 1)
            self.assertEqual(h.fs.space(name).available, before - 5)
            self.assertEqual(h.file_io("lseek", fd, 0, 0, 0), 0)
            self.assertEqual(h.file_io("read", fd, buf, 5, 0), 5)
            self.assertEqual(h.read(buf, 5), b"Yello")
            self.assertEqual(z.read("assets/tree/item"), b"hello")
            h.file_io("close", fd, 0, 0, 0)

    def test_signed_bytes_and_missing_signer(self):
        self.assertEqual(signature_hash(bytes([255, 128])), (31 - 1) * 31 - 128)
        with ZipFile(BytesIO(), "w") as z, self.assertRaisesRegex(RuntimeError, "no v1 signer"):
            package_hash(z)

    def test_condition_wakes_and_relocks(self):
        h = Host()
        s = h.scheduler
        # Exercise the transition without depending on a specific APK or entry address.
        s.spawn(h.trap("gettid"), 0)
        main = s.current
        worker = s.threads[2]
        self.assertNotEqual(main.tls, worker.tls)
        s.lock(123)
        s.wait_condition(42, 123)
        self.assertEqual(main.resume_lock, 123)
        self.assertNotIn(123, s.locks)
        self.assertIs(s.choose(), worker)
        s.current = worker
        s.wake("cond", 42)
        self.assertIs(s.choose(), main)
        self.assertIsNone(main.wait)

    def test_timer_only_wait_advances_guest_clock(self):
        h = Host()
        s = h.scheduler
        now = s.now
        s.block("sleep", now + 10**9)
        self.assertIs(s.choose(), s.current)
        self.assertEqual(s.now, now + 10**9)
        self.assertIsNone(s.current.wait)
        s.lock(100)
        s.current.deadline = s.now + 1
        s.wait_condition(20, 100)
        self.assertTrue(s.choose().timed_out)

    def test_bounded_compare_does_not_require_nul(self):
        h = Host()
        tail = HEAP + HEAP_SIZE - 3
        h.uc.mem_write(tail, b"xyz")
        self.assertEqual(h.dispatch("strncmp", tail, h.blob(b"xyz"), 3, 0), 0)
        self.assertEqual(h.dispatch("strnlen", tail, 3, 0, 0), 3)

    def test_looper_delivers_pipe_data(self):
        h = Host()

        def call(name, *args):
            return h.call(name, h.trap(name), *args)

        loop = call("ALooper_prepare", 1)
        pair = h.alloc(8)
        call("pipe", pair)
        rx, tx = struct.unpack("<ii", h.read(pair, 8))
        call("ALooper_addFd", loop, rx, 77, 1, 0, 1234)
        call("write", tx, h.blob(b"z"), 1)
        out = h.alloc(16)
        self.assertEqual(call("ALooper_pollOnce", 0, out, out + 4, out + 8), 77)
        self.assertEqual(struct.unpack("<iiQ", h.read(out, 16)), (rx, 1, 1234))
        self.assertEqual(call("read", rx, out, 1), 1)
        self.assertEqual(h.read(out, 1), b"z")
        self.assertEqual(call("ALooper_pollOnce", 0, 0, 0, 0), (1 << 64) - 3)

    def test_epoll_preserves_64bit_token_and_wakes(self):
        h = Host()
        buf = h.alloc(32)
        h.io.dispatch("pipe", buf, 0, 0, 0)
        rx, tx = struct.unpack("<ii", h.read(buf, 8))
        ep = h.io.dispatch("epoll_create", 32, 0, 0, 0)
        token = 0x1234567887654321
        entry = h.blob(struct.pack("<I4xQ", 1, token))
        self.assertEqual(h.io.dispatch("epoll_ctl", ep, 1, rx, entry), 0)
        self.assertEqual(h.io.dispatch("epoll_wait", ep, buf, 1, 0), 0)
        h.io.dispatch("epoll_wait", ep, buf, 1, -1)
        self.assertEqual(h.scheduler.current.wait, ("io", 0))
        self.assertEqual(h.io.dispatch("write", tx, h.blob(b"x"), 1, 0), 1)
        self.assertIsNone(h.scheduler.current.wait)
        self.assertEqual(h.scheduler.current.io_result, 1)
        self.assertEqual(struct.unpack("<I4xQ", h.read(buf, 16)), (1, token))
        self.assertEqual(h.io.dispatch("epoll_wait", ep, buf, 1, 0), 1)
        self.assertEqual(h.io.dispatch("epoll_ctl", ep, 2, rx, 0), 0)
        self.assertEqual(h.io.dispatch("epoll_wait", ep, buf, 1, 0), 0)

    def test_device_id_is_scoped_to_this_process(self):
        h = Host()
        self.assertRegex(h.jni.secure_id, r"^[a-f0-9]{16}$")
        self.assertNotEqual(h.jni.secure_id, Host().jni.secure_id)

    def test_signaler_is_offline(self):
        h = Host()
        self.assertEqual(h.dispatch("socket", 2, 2, 0, 0), -1)
        self.assertEqual(h.read(h.scheduler.current.errno, 4), struct.pack("<i", 100))

    def test_mprotect_can_only_reassert_mapped_data_permissions(self):
        h = Host()
        self.assertEqual(h.dispatch("mprotect", HEAP, 0x304, 3, 0), 0)
        for addr, flags in [(HEAP, 7), (HEAP + 1, 3), (HEAP + HEAP_SIZE, 3)]:
            with self.assertRaises(RuntimeError):
                h.dispatch("mprotect", addr, 0x304, flags, 0)

    def test_sparse_reservation_and_partial_unmap(self):
        h = Host()
        mappings = h.mappings
        address = mappings.dispatch("mmap", 0, 8 << 30, 0, 0x4022)
        self.assertEqual(mappings.committed, 0)
        mappings.dispatch("mprotect", address + 4096, 4096, 3, 0)
        self.assertEqual(mappings.committed, 4096)
        h.uc.mem_write(address + 4096, b"test")
        mappings.dispatch("mprotect", address + 4096, 4096, 1, 0)
        self.assertEqual(h.read(address + 4096, 4), b"test")
        mappings.dispatch("munmap", address + 4096, 4096, 0, 0)
        self.assertEqual(mappings.committed, 0)
        with self.assertRaisesRegex(RuntimeError, "outside reserved"):
            mappings.dispatch("mprotect", address, 8192, 3, 0)

    def test_qsort_reenters_guest_comparator(self):
        class SortHost(Host):
            def dispatch(self, name, a, b, c, d):
                if name == "cmp":
                    return self.read(a, 1)[0] - self.read(b, 1)[0]
                return super().dispatch(name, a, b, c, d)

        h = SortHost()
        ptr = h.blob(b"facbad")
        h.call("sort", h.trap("qsort"), ptr, 6, 1, h.trap("cmp"))
        self.assertEqual(h.read(ptr, 6), b"aabcdf")

    def test_signature_adapter_checks_actual_message(self):
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import padding, rsa

        key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        der = key.public_key().public_bytes(
            serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo
        )
        signature = key.sign(b"test", padding.PKCS1v15(), hashes.SHA256())
        verifier = Verifier()
        verifier.init_verify(der)
        verifier.update(b"te")
        verifier.update(b"st")
        self.assertTrue(verifier.verify(signature))
        verifier.update(b"different")
        self.assertFalse(verifier.verify(signature))

    def test_semaphore_wakeup_and_timeout(self):
        h = Host()
        s = h.scheduler
        sem = h.alloc(32)
        self.assertEqual(s.semaphore("sem_init", sem, 0, 1), 0)
        self.assertEqual(s.semaphore("sem_trywait", sem, 0, 0), 0)
        self.assertEqual(s.semaphore("sem_trywait", sem, 0, 0), -1)
        self.assertEqual(h.read(s.current.errno, 4), struct.pack("<i", 11))
        s.semaphore("sem_wait", sem, 0, 0)
        self.assertEqual(s.current.wait, ("sem", sem))
        s.spawn(h.trap("gettid"), 0)
        s.current = s.threads[2]
        s.semaphore("sem_post", sem, 0, 0)
        self.assertIsNone(s.threads[1].wait)
        self.assertEqual(s.semaphores[sem], 0)
        deadline = h.blob(struct.pack("<qq", *divmod(s.now + s.epoch, 10**9)))
        s.semaphore("sem_timedwait", sem, deadline, 0)
        s.choose()
        s.choose()
        self.assertEqual(s.threads[2].io_result, (1 << 64) - 1)
        self.assertEqual(h.read(s.threads[2].errno, 4), struct.pack("<i", 110))

    def test_world_loading_float_math_uses_arm64_registers(self):
        import math

        from unicorn.arm64_const import UC_ARM64_REG_S0, UC_ARM64_REG_S1

        h = Host()

        def bits(f):
            return struct.unpack("<I", struct.pack("<f", f))[0]

        for name, a, b, expected in (
            ("atanf", 1, 0, math.pi / 4),
            ("tanf", 0, 0, 0),
            ("acosf", 0, 0, math.pi / 2),
            ("asinf", 0, 0, 0),
            ("exp2f", 3, 0, 8),
            ("log10f", 100, 0, 2),
            ("hypotf", 3, 4, 5),
        ):
            h.uc.reg_write(UC_ARM64_REG_S0, bits(a))
            h.uc.reg_write(UC_ARM64_REG_S1, bits(b))
            h.dispatch(name, 0, 0, 0, 0)
            self.assertEqual(h.uc.reg_read(UC_ARM64_REG_S0), bits(expected), name)

    def test_python_frexp_ldexp_signed_exponent(self):
        from unicorn.arm64_const import UC_ARM64_REG_D0

        h = Host()
        output = h.alloc(4)

        def bits(value):
            return struct.unpack("<Q", struct.pack("<d", value))[0]

        h.uc.reg_write(UC_ARM64_REG_D0, bits(0.125))
        h.dispatch("frexp", output, 0, 0, 0)
        self.assertEqual(h.uc.reg_read(UC_ARM64_REG_D0), bits(0.5))
        self.assertEqual(h.read(output, 4), struct.pack("<i", -2))
        h.dispatch("ldexp", 0xFFFFFFFE, 0, 0, 0)
        self.assertEqual(h.uc.reg_read(UC_ARM64_REG_D0), bits(0.125))

    def test_texture_image_upload_copies_a_guest_buffer(self):
        import ctypes
        from unittest.mock import Mock

        from unicorn.arm64_const import UC_ARM64_REG_SP, UC_ARM64_REG_X0

        from .angle import Angle

        h = Host()
        gl = Angle.__new__(Angle)
        gl.egl, gl.gl, gl.handles, gl.info = None, Mock(), {}, {}

        def get_integer(key, dest):
            dest._obj.value = 4 if key.value == 0xCF5 else 0

        gl.gl.glGetIntegerv.side_effect = get_integer
        pixels = b"\x00\x01\x02\x03" * 2
        sp = h.blob(struct.pack("<Q", h.blob(pixels)))
        h.uc.reg_write(UC_ARM64_REG_SP, sp)
        for i, arg in enumerate((1, 0, 0x1908, 0x1401), 4):
            h.uc.reg_write(UC_ARM64_REG_X0 + i, arg)
        gl.dispatch(h, "glTexImage2D", 0xDE1, 0, 0x1908, 2)
        self.assertEqual(ctypes.string_at(gl.gl.glTexImage2D.call_args.args[-1], 8), pixels)
        h.uc.mem_write(sp, bytes(8))
        gl.dispatch(h, "glTexImage2D", 0xDE1, 0, 0x1908, 2)
        self.assertIsNone(gl.gl.glTexImage2D.call_args.args[-1])
        h.uc.reg_write(UC_ARM64_REG_X0 + 6, 0x1907)
        with self.assertRaisesRegex(RuntimeError, "unsupported texture format"):
            gl.dispatch(h, "glTexImage2D", 0xDE1, 0, 0x1908, 2)
        self.assertEqual(gl.gl.glTexImage2D.call_count, 2)

    def test_world_render_target(self):
        from unittest.mock import Mock

        from .angle import Angle
        from .arm64 import UC_ARM64_REG_X0

        host = Host()
        graphics = Angle.__new__(Angle)
        graphics.gl, graphics.egl, graphics.handles = Mock(), None, {}
        host.uc.reg_write(UC_ARM64_REG_X0 + 4, 2)
        graphics.dispatch(host, "glFramebufferTexture2D", 0x8D40, 0x8CE0, 0xDE1, 86)
        args = graphics.gl.glFramebufferTexture2D.call_args.args
        self.assertEqual([arg.value for arg in args], [0x8D40, 0x8CE0, 0xDE1, 86, 2])
        with self.assertRaisesRegex(RuntimeError, "renderbuffer"):
            graphics.dispatch(host, "glRenderbufferStorage", 0x8D41, 0x8058, 8192, 8192)

    def test_guest_errors_survive_capture_and_pbo_uses_guest_memory(self):
        import ctypes as ct
        from unittest.mock import Mock, call

        from .angle import Angle
        from .arm64 import UC_ARM64_REG_X0

        h = Host()
        g = Angle.__new__(Angle)
        g.gl, g.egl, g.handles = Mock(), Mock(), {1: 11, 2: 22}
        g.current_context, g.pending_errors, g.pack_buffers = 1, {}, {}
        g.info, g.capture = {"swaps": 0}, True
        g.integer = lambda key: {0x88ED: 42, 0x8CAA: 7}[key]
        g.gl.glGetError.side_effect = [0x501, 0, 0]
        g.dispatch(h, "eglSwapBuffers", 1, 2, 0, 0)
        self.assertEqual(g.gl.glBindBuffer.call_args_list, [call(0x88EB, 0), call(0x88EB, 42)])
        self.assertEqual(g.gl.glBindFramebuffer.call_args_list, [call(0x8CA8, 0), call(0x8CA8, 7)])
        self.assertEqual(g.dispatch(h, "glGetError", 0, 0, 0, 0), 0x501)
        g.gl.glGetError.side_effect = [0, 0x502]
        with self.assertRaisesRegex(RuntimeError, "readback"):
            g.dispatch(h, "eglSwapBuffers", 1, 2, 0, 0)
        for i, value in enumerate((0x1908, 0x1401, 0), 4):
            h.uc.reg_write(UC_ARM64_REG_X0 + i, value)
        g.dispatch(h, "glReadPixels", 0, 0, 6, 6)
        self.assertIsNone(g.gl.glReadPixels.call_args.args[-1])
        pixels = ct.create_string_buffer(b"data")
        g.gl.glMapBufferRange.return_value = ct.addressof(pixels)
        ref = g.dispatch(h, "glMapBufferRange", 0x88EB, 0, 4, 1)
        self.assertNotEqual(ref, ct.addressof(pixels))
        self.assertEqual(h.read(ref, 4), b"data")
        h.uc.reg_write(UC_ARM64_REG_X0 + 6, 0x1000)
        with self.assertRaisesRegex(RuntimeError, "pixel readback"):
            g.dispatch(h, "glReadPixels", 0, 0, 6, 6)

    def test_guest_unwinder_sees_only_guest_images(self):
        seen = []

        class Callback(Host):
            def dispatch(self, name, a, b, c, d):
                if name == "visit":
                    base, label, headers, count = struct.unpack("<QQQH", self.read(a, 26))
                    seen.append((base, self.text(label), headers, count, b, c))
                    return 7
                return super().dispatch(name, a, b, c, d)

        h = Callback()
        hdr = bytearray(64)
        hdr[:4] = b"\x7fELF"
        struct.pack_into("<Q", hdr, 32, 64)
        struct.pack_into("<HH", hdr, 54, 56, 1)
        image = h.blob(bytes(hdr) + bytes(56))
        h.images = [(image, "one.so"), (image, "two.so")]
        self.assertEqual(h.call("walk", h.trap("dl_iterate_phdr"), h.trap("visit"), 123), 7)
        self.assertEqual(seen, [(image, "one.so", image + 64, 1, 64, 123)])
        self.assertFalse(h.phdr_iters)
        p = h.alloc(4)
        local = h.blob(struct.pack("<QQ", p, 4))
        remote = h.blob(struct.pack("<QQ", image, 4))
        self.assertEqual(h.call("copy", h.trap("syscall"), 270, 1, local, 1, remote, 1, 0), 4)
        self.assertEqual(h.read(p, 4), b"\x7fELF")
        self.assertEqual(
            h.call("copy", h.trap("syscall"), 270, 2, local, 1, remote, 1, 0), (1 << 64) - 1
        )

    def test_checked_guest_strings(self):
        h = Host()
        dest = h.alloc(4)
        src = h.blob(b"abc\0")
        self.assertEqual(h.dispatch("__strcpy_chk", dest, src, 4, 0), dest)
        self.assertEqual(h.cstr(dest), b"abc")
        with self.assertRaises(RuntimeError):
            h.dispatch("__strcat_chk", dest, src, 4, 0)
        dup = h.dispatch("strndup", dest, 2, 0, 0)
        self.assertEqual(h.cstr(dup), b"ab")
        h.heap.free(dup)

    def test_poll_resume_does_not_starve_resource_threads(self):
        h = Host()
        s = h.scheduler
        s.spawn(h.trap("gettid"), 0)
        third = s.spawn(h.trap("gettid"), 0)
        self.assertEqual(s.choose(after=2).tid, third)

    def test_texture_buffer_reuse_preserves_exact_guest_extent(self):
        from .heap import LIMIT

        h = Host()
        self.assertLess(HEAP + LIMIT, 1 << 32)
        p = h.heap.malloc(427280)
        h.heap.free(p)
        top = h.heap.top
        q = h.heap.malloc(427500)
        self.assertEqual(q, p)
        self.assertEqual(h.heap.top, top)
        self.assertEqual(h.heap.remaining(q), 427500)
        self.assertEqual(h.heap.remaining(q + 427500), 0)
        self.assertEqual(h.heap.realloc(q, 427520), q)
        self.assertEqual(h.heap.remaining(q), 427520)
        for n in (4096, 4097, 8191, 8192, 8193, 427280, 1 << 25):
            cap = h.heap.capacity(n)
            self.assertGreaterEqual(cap, n)
            self.assertLessEqual(cap, n + n // 16)
            self.assertEqual(cap % 16, 0)

    def test_guest_heap_grows_in_chunks(self):
        h = Host()
        h.heap.alloc(HEAP_SIZE)
        self.assertGreater(h.heap.end, HEAP + HEAP_SIZE)
        p = h.heap.malloc(512)
        h.uc.mem_write(p, b"ok")
        self.assertEqual(h.read(p, 2), b"ok")

    def test_guest_heap_reuse_and_bounds(self):
        h = Host()
        # malloc/free may recycle blocks, but must not recycle JNI references.
        sentinel = h.blob(b"keep")
        p = h.heap.malloc(37)
        h.uc.mem_write(p, b"x" * 37)
        self.assertEqual(h.heap.remaining(p + 7), 30)
        self.assertEqual(h.heap.remaining(p + 37), 0)
        h.heap.free(p)
        self.assertEqual(h.heap.remaining(p), 0)
        with self.assertRaisesRegex(RuntimeError, "invalid guest free"):
            h.heap.free(p)
        q = h.heap.malloc(42, clear=True)
        self.assertEqual(q, p)
        self.assertEqual(h.read(q, 42), bytes(42))
        h.uc.mem_write(q, b"test")
        r = h.heap.realloc(q, 1024)
        self.assertEqual(h.read(r, 4), b"test")
        self.assertEqual(h.heap.remaining(q), 0)
        self.assertEqual(h.read(sentinel, 4), b"keep")
        self.assertEqual(h.heap.stats()["live_malloc_bytes"], 1024)
        self.assertEqual(h.heap.malloc(13, align=256) % 256, 0)
        top = h.heap.top
        with self.assertRaisesRegex(RuntimeError, "heap exhausted"):
            h.heap.malloc(1 << 32)
        self.assertEqual(h.heap.top, top)

    def test_offline_loader_can_finish_a_long_tick_but_idle_worker_still_stops(self):
        from unittest.mock import patch

        from .offline import OfflineLaunch

        host = Host()
        host.call("park", host.trap("gettid"))
        scheduler = host.scheduler
        tid = scheduler.spawn(host.trap("gettid"), 0)
        host.jni.launch = OfflineLaunch(1, world=True)

        def loading(*args, **kwargs):
            if scheduler.current.slices % 256 == 0:
                host.asset_reads.append(("texture", 1))
            if scheduler.current.slices == 8300:
                scheduler.pause = True

        with patch.object(host.uc, "emu_start", loading):
            host.resume_worker()
        self.assertEqual(scheduler.threads[tid].slices, 8300)
        with (
            patch.object(host.uc, "emu_start", lambda *args, **kwargs: None),
            self.assertRaisesRegex(RuntimeError, "scheduling budget"),
        ):
            host.resume_worker()
        self.assertEqual(scheduler.threads[tid].slices, 8300 + 1024)

    def test_loading_progress_covers_work_after_reading(self):
        h = Host()
        s = h.scheduler
        before = s.activity()
        p = h.heap.malloc(128)
        self.assertNotEqual(s.activity(), before)
        h.heap.free(p)
        after = s.activity()
        p = h.heap.malloc(128)
        h.heap.free(p)
        self.assertEqual(s.activity(), after)
        h.asset_reads.append(("file", 42))
        self.assertNotEqual(s.activity(), after)

    def test_frame_clock_does_not_double_count(self):
        s = Host().scheduler
        start = s.now
        s.finish_frame(start)
        self.assertEqual(s.now, start + 1_000_000_000 // 60)
        s.now = start + 100_000_000
        s.finish_frame(start)
        self.assertEqual(s.now, start + 100_000_000)

    def test_loading_conversions(self):
        h = Host()
        self.assertEqual(h.dispatch("wctob", 65, 0, 0, 0), 65)
        data = h.blob(b"abc\0")
        ptr = h.blob(struct.pack("<Q", data))
        buf = h.alloc(48)
        self.assertEqual(h.dispatch("mbsrtowcs", buf, ptr, 2, 0), 2)
        self.assertEqual(h.read(buf, 8), "ab".encode("utf-32-le"))
        self.assertEqual(h.read(ptr, 8), struct.pack("<Q", data + 2))
        self.assertEqual(h.dispatch("mbsrtowcs", buf, ptr, 2, 0), 1)
        self.assertEqual(h.read(ptr, 8), bytes(8))
        # Integer precision and double value are stored in separate AAPCS64 save areas.
        gp = h.blob(struct.pack("<Q", 3))
        fp = h.blob(struct.pack("<d", 1.23456))
        args = h.blob(struct.pack("<QQQii", 0, gp + 8, fp + 16, -8, -16))
        self.assertEqual(h.dispatch("vsnprintf", buf, 48, h.blob(b"%.*g\0"), args), 4)
        self.assertEqual(h.cstr(buf), b"1.23")

    @unittest.skipUnless(os.getenv("NL_NATIVE_LIBC"), "set NL_NATIVE_LIBC to the optional DLL")
    def test_native_fallback_and_short_calls(self):
        h = Host(native_libc=os.environ["NL_NATIVE_LIBC"])
        self.addCleanup(h.native_libc.close)

        def call(name, *args):
            return h.call(name, h.trap(name), *args)

        from unicorn.arm64_const import UC_ARM64_REG_S0

        for power, expected in ((2, 6.0), (0xFFFFFFFE, 0.375)):
            h.uc.reg_write(UC_ARM64_REG_S0, struct.unpack("<I", struct.pack("<f", 1.5))[0])
            call("ldexpf", power)
            self.assertEqual(
                h.uc.reg_read(UC_ARM64_REG_S0), struct.unpack("<I", struct.pack("<f", expected))[0]
            )
        if h.native_libc.max_op >= 15:
            self.assertEqual(h.native_libc.counts()["ldexpf"], 2)

        # Native register handling still uses exactly the host allocator.
        address = call("malloc", 32)
        self.assertEqual(h.heap.remaining(address), 32)
        address = call("realloc", address, 384)
        self.assertEqual(h.heap.remaining(address), 384)
        call("free", address)
        self.assertEqual(h.heap.remaining(address), 0)
        self.assertEqual(h.native_libc.counts()["malloc"], 1)
        with self.assertRaisesRegex(RuntimeError, "invalid guest free"):
            call("free", address)
        a = h.blob(b"abZ\0")
        b = h.blob(b"abc\0")
        self.assertEqual(call("strcmp", a, b), (1 << 64) - 1)
        self.assertEqual(call("strncmp", a, b, 2), 0)
        self.assertEqual(call("memchr", b, 99, 3), b + 2)
        self.assertEqual(call("memmove", b + 1, b, 2), b + 1)
        self.assertEqual(h.cstr(b), b"aab")
        tail = HEAP + HEAP_SIZE - 2
        h.uc.mem_write(tail, b"a\0")
        self.assertEqual(call("strlen", tail), 1)
        self.assertEqual(h.native_libc.counts()["strlen"], 1)
        self.assertEqual(call("__strlen_chk", tail, 2), 1)
        with self.assertRaisesRegex(RuntimeError, "unterminated"):
            call("__strlen_chk", tail, 1)
        self.assertEqual(call("__memmove_chk", b, a, 3, 3), b)
        with self.assertRaisesRegex(RuntimeError, "buffer too small"):
            call("__memcpy_chk", b, a, 3, 2)
        self.assertEqual(call("pthread_mutex_lock", a), 0)
        self.assertEqual(h.scheduler.locks[a], (1, 1))
        self.assertEqual(call("pthread_mutex_unlock", a), 0)
        self.assertNotIn(a, h.scheduler.locks)
        if h.native_libc.max_op >= 14:
            self.assertEqual(h.native_libc.counts()["pthread_mutex_lock"], 1)
            self.assertEqual(h.native_libc.counts()["__memmove_chk"], 1)
            self.assertEqual(h.native_libc.counts()["__memcpy_chk"], 0)
        big = h.alloc(8192)
        self.assertEqual(call("memset", big, 42, 8192), big)
        self.assertEqual(h.read(big, 8192), b"*" * 8192)
        self.assertEqual(h.calls["memset"], 1)
        with self.assertRaisesRegex(RuntimeError, "missing"):
            call("missing")

    def test_engine_ready_requires_structured_runtime_event(self):
        h = Host()
        j = h.jni
        j.runtime_message("engineIsReady")
        j.runtime_message('{"debug":"event:engineIsReady()"}')
        j.runtime_message('{"native_call_rn":"event:engineIsReadyLater()"}')
        self.assertIsNone(j.ready_at)
        j.ticks = 57
        owner = j.clazz("com/mojang/minecraftpe/MainActivity")
        method = j.dispatch(
            "jni:33", j.env, owner, h.blob(b"setRuntimeMsg\0"), h.blob(b"(Ljava/lang/String;)V\0")
        )
        message = j.string('{"native_call_rn":"event:engineIsReady()","patch":""}')
        gp = h.blob(struct.pack("<Q", message))
        va = h.blob(struct.pack("<QQQii", gp, 0, 0, 0, 0))
        h.call("setRuntimeMsg", h.trap("jni:62"), j.env, j.activity, method, va)
        self.assertEqual(j.ready_at, 57)
        j.ticks = 70
        j.runtime_message('{"native_call_rn":"event:engineIsReady()","top_screen":"test"}')
        self.assertEqual(j.top_screen, "test")
        self.assertEqual(j.ready_at, 57)
        self.assertEqual(h.logs.count(("MainActivity", "event:engineIsReady()")), 1)

    def test_worker_readiness_yields_to_host(self):
        from unicorn.arm64_const import (
            UC_ARM64_REG_X1,
            UC_ARM64_REG_X2,
            UC_ARM64_REG_X3,
        )

        h = Host()
        h.until_ready = True
        j = h.jni
        owner = j.clazz("com/mojang/minecraftpe/MainActivity")
        method = j.dispatch(
            "jni:33", j.env, owner, h.blob(b"setRuntimeMsg\0"), h.blob(b"(Ljava/lang/String;)V\0")
        )
        message = j.string('{"native_call_rn":"event:engineIsReady()"}')
        stack = h.blob(struct.pack("<Q", message))
        va = h.blob(struct.pack("<QQQii", stack, 0, 0, 0, 0))
        h.call("park", h.trap("gettid"))
        h.scheduler.spawn(h.trap("jni:62"), j.env)
        h.uc.reg_write(UC_ARM64_REG_X1, j.activity)
        h.uc.reg_write(UC_ARM64_REG_X2, method)
        h.uc.reg_write(UC_ARM64_REG_X3, va)
        h.resume_worker()
        self.assertEqual(h.thread, 1)
        self.assertTrue(h.scheduler.pause)
        self.assertEqual(j.ready_at, 0)

    def test_until_ready_is_a_separate_goal(self):
        with self.assertRaisesRegex(ValueError, "--until-ready"):
            run("not-used", "engine", until_ready=True)
        with self.assertRaisesRegex(ValueError, "--until-ready"):
            run("not-used", "engine", angle="not-used", ticks=1, until_ready=True)

    def test_va_list_mixed_float_and_integer_arguments(self):
        h = Host()
        gp = h.blob(struct.pack("<QQ", h.blob(b"sample\0"), 42))
        fp = h.blob(struct.pack("<d", 1.25))
        stack = h.blob(struct.pack("<Qd", 17, 3.5))
        args = h.blob(struct.pack("<QQQii", stack, gp + 16, fp + 16, -16, -16))
        self.assertEqual(h.format_args(b"%s,%d,%.2f,%d,%g", h.varargs(args)), b"sample,42,1.25,17,3.5")

    def test_storage_roots_do_not_migrate_onto_themselves(self):
        from .jni import MAIN, STRING
        from .memory_volume import MemoryVolume

        h = Host()
        j = h.jni

        def query(name, arg=None):
            sig = STRING if arg is None else "(Ljava/lang/String;)Ljava/lang/String;"
            ident = j.dispatch(
                "jni:33",
                j.env,
                j.clazz(MAIN),
                h.blob(name.encode() + b"\0"),
                h.blob(sig.encode() + b"\0"),
            )
            stack = h.blob(struct.pack("<Q", j.string(arg))) if arg else 0
            va = h.blob(struct.pack("<QQQii", stack, 0, 0, 0, 0))
            return j.strings[j.invoke(35, j.activity, ident, va)]

        self.assertEqual(query("getRomSize"), str(h.fs.space("/data/files").capacity))
        self.assertEqual(query("getInternalStoragePath"), "/data")
        self.assertEqual(query("getFilesStoragePath"), "/data/files")
        self.assertEqual(query("getFileSharingStoragePath"), "/sdcard/files")
        self.assertEqual(query("getExternalStoragePath"), "/sdcard/files")
        legacy = "getLegacyExternalStoragePath"
        self.assertEqual(query(legacy, "games/com.netease"), "")
        h.fs.mount("/sdcard/games/com.netease", MemoryVolume())
        self.assertEqual(query(legacy, "games/com.netease"), "/sdcard")
        self.assertEqual(query(legacy, "../data/files"), "")

    def test_reject_non_elf(self):
        apk = BytesIO()
        with ZipFile(apk, "w") as z:
            z.writestr("lib/arm64-v8a/libbad.so", b"bad")
        with self.assertRaisesRegex(ValueError, "not ELF"), ZipFile(apk) as archive:
            load(Host(), archive, "libbad.so")


class LocalApkTest(unittest.TestCase):
    @unittest.skipUnless(os.getenv("NL_SMOKE_APK"), "set NL_SMOKE_APK to the fixture APK")
    def test_native_window(self):
        frame = render(os.environ["NL_SMOKE_APK"])
        self.assertEqual(len(frame), 320 * 180 * 4)
        self.assertEqual(frame[:4], bytes([0, 0, 100, 255]))
        self.assertEqual(frame[64:68], bytes([12, 0, 200, 255]))
        self.assertEqual(frame[-4:], bytes([255, 255, 100, 255]))

    @unittest.skipUnless(os.getenv("NL_AGENT_APK"), "set NL_AGENT_APK to a NetherLink APK")
    def test_agent(self):
        r = run(os.environ["NL_AGENT_APK"], "agent")
        self.assertEqual(r["JNI_OnLoad"], "0x10006")
        self.assertEqual(r["abi"], "arm64-v8a")
        self.assertFalse(json.loads(r["status"])["ok"])

    @unittest.skipUnless(os.getenv("NL_ENGINE_APK"), "set NL_ENGINE_APK to a dev launcher APK")
    def test_engine_bootstrap(self):
        r = run(os.environ["NL_ENGINE_APK"], "engine", probe=True)
        self.assertGreater(r["constructors"], 0)
        self.assertTrue(r["nativeGetEngineVersion"])
        self.assertTrue(r["nativeGetGameSemVerString"])
        self.assertIn(
            ["com/google/androidgamesdk/GameActivity", "onResumeNative", "(J)V"], r["registered"]
        )
        self.assertTrue(any("android_main starting" in msg for _, msg in r["logs"]))
        self.assertGreater(r["calls"]["AAsset_read"], 0)
        self.assertIn("getScreenHeight", [key[2] for key in r["invoked"]])
        self.assertIn("getSecureId", [k[2] for k in r["invoked"]])
        self.assertIn(
            ("assets/vanilla.mcp", "/data/files/games/com.netease/vanilla.mcp", 1),
            r["asset_copies"],
        )
        self.assertEqual(
            r["lifecycle"],
            [
                "onStartNative",
                "onResumeNative",
                "onSurfaceCreatedNative",
                "onSurfaceChangedNative",
                "onWindowFocusChangedNative",
            ],
        )
        self.assertEqual([data for _, _, data in r["events"][:5]], ["0b", "0c", "01", "03", "07"])
        self.assertGreater(len(r["threads"]), 2)
        self.assertEqual(r["blocked"], "unimplemented import eglGetDisplay")

    @unittest.skipUnless(
        os.getenv("NL_ENGINE_APK") and os.getenv("NL_ANGLE"), "set NL_ENGINE_APK and NL_ANGLE"
    )
    def test_engine_egl(self):
        r = run(os.environ["NL_ENGINE_APK"], "engine", angle=os.environ["NL_ANGLE"])
        self.assertIn("gles", r["graphics"], r.get("blocked"))
        self.assertGreaterEqual(r["graphics"]["swaps"], 2)
        self.assertTrue(any("graphics context was gained" in msg for _, msg in r["logs"]))
        self.assertGreaterEqual(r["ticks"], 25, r.get("blocked"))
        self.assertGreater(r["filesystem"]["written"], 0)
        self.assertTrue(any(n > 0 for _, n in r["filesystem"]["space_queries"]))
        self.assertTrue(r["signature_checks"] and all(r["signature_checks"]))
        self.assertGreater(r["graphics"]["draws"], 0)
        self.assertFalse(r["graphics"]["uniform"])
        self.assertTrue(any(count > 0 for _, _, count in r["asset_copies"]))
        self.assertIn("runNativeCallbackOnUiThread", [key[2] for key in r["invoked"]])


if __name__ == "__main__":
    unittest.main()
