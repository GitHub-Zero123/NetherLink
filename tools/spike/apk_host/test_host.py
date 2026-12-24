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
from .java_security import Verifier
from .loader import load
from .native import render
from .package_info import package_hash, signature_hash
from .run import run
from .runtime import HEAP, HEAP_SIZE, Host


class HostTest(unittest.TestCase):
    def test_guest_calls_jni_through_table(self):
        host = Host()
        env = host.jni.env
        (table,) = struct.unpack("<Q", host.read(env, 8))
        (fn,) = struct.unpack("<Q", host.read(table + 167 * 8, 8))
        ref = host.call("NewStringUTF", fn, env, host.blob(b"arm64\0"))
        self.assertEqual(host.jni.strings[ref], "arm64")
        self.assertEqual(host.calls["jni:167"], 1)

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

    def test_poll_resume_does_not_starve_resource_threads(self):
        h = Host()
        s = h.scheduler
        s.spawn(h.trap("gettid"), 0)
        third = s.spawn(h.trap("gettid"), 0)
        self.assertEqual(s.choose(after=2).tid, third)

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
