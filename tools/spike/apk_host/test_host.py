"""Unit tests plus opt-in integration tests for trusted local APKs."""

import json
import os
import struct
import unittest
from io import BytesIO
from zipfile import ZipFile

from loader import load
from native import render
from run import run
from runtime import Host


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
        h.apk = apk

        def guest(symbol, *args):
            return h.call(symbol, h.trap(symbol), *args)

        self.assertEqual(guest("AAssetManager_open", h.jni.assets, h.blob(b"../README.md\0"), 2), 0)
        file = guest("AAssetManager_open", h.jni.assets, h.blob(b"test\0"), 2)
        buffer = h.alloc(3)
        self.assertEqual(guest("AAsset_read", file, buffer, 2), 2)
        self.assertEqual(guest("AAsset_read", file, buffer + 2, 2), 1)
        self.assertEqual(h.read(buffer, 3), b"abc")
        guest("AAsset_close", file)
        self.assertNotIn(file, h.files)

    def test_reject_non_elf(self):
        apk = BytesIO()
        with ZipFile(apk, "w") as z:
            z.writestr("lib/arm64-v8a/libbad.so", b"bad")
        with self.assertRaisesRegex(ValueError, "not ELF"):
            load(Host(), apk, "libbad.so")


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
        self.assertIn("HardwareInformation.getSecureId", r["blocked"])


if __name__ == "__main__":
    unittest.main()
