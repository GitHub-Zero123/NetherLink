"""Guest bridge tests use a stub only for the target APK's native entry point."""

import json
import os
import struct
import subprocess
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

from .offline import (
    CALLBACK,
    HIDE_LAUNCHER,
    HUD_STATUS,
    IN_WORLD,
    PROBE,
    SCRIPT,
    SECOND,
    WORLDS,
    OfflineLaunch,
    mount_world_config,
)
from .run import Progress, probe_pause, run, settle
from .runtime import Host
from .vfs import OpenMode


class RecordingHost(Host):
    def __init__(self):
        super().__init__()
        self.sent = []
        self.launch = OfflineLaunch(self.trap("test.nativeJsCall"))
        self.jni.launch = self.launch

    def dispatch(self, name, a, b, c, d):
        if name == "test.nativeJsCall":
            self.sent.append((self.thread, a, b, json.loads(self.jni.strings[c]), d))
            return 0
        return super().dispatch(name, a, b, c, d)

    def invoke(self, receiver, name, sig, *args):
        j = self.jni
        cls = j.clazz(j.objects[receiver])
        method = j.dispatch(
            "jni:33", j.env, cls, self.blob(name.encode() + b"\0"), self.blob(sig.encode() + b"\0")
        )
        stack = self.blob(struct.pack(f"<{len(args)}Q", *args)) if args else 0
        va = self.blob(struct.pack("<QQQii", stack, 0, 0, 0, 0))
        self.call(name, self.trap("jni:62"), j.env, receiver, method, va)

    def tick(self):
        self.invoke(self.jni.activity, "tick", "()V")

    def reply(self, value, code=0):
        ref = self.jni.string(json.dumps({"ret": value}))
        self.invoke(self.launch.pending, "Result", "(ILjava/lang/String;)V", code, ref)


class OfflineTests(unittest.TestCase):
    def test_progress_reports_accepted_stages_without_waiting_ten_seconds(self):
        h = RecordingHost()
        h.angle = None
        h.jni.ready_at = 0
        h.launch.world = True
        events = []
        progress = Progress(events.append)
        progress(h)
        progress(h)
        h.tick()
        h.reply([42, "2.7.13"])
        progress(h)
        h.tick()
        h.reply(None)
        progress(h)
        h.tick()
        h.reply(True)
        progress(h)
        self.assertEqual(
            [e["stage"] for e in events], ["probe", "start_world", "confirm_in_world", "done"]
        )
        self.assertEqual(events[1]["probe"]["answer"], 42)
        self.assertFalse(events[2]["in_world"])
        self.assertTrue(events[3]["in_world"])

    def test_save_created_is_not_world_entry(self):
        from io import BytesIO

        from .vfs import Source

        h = RecordingHost()
        h.launch.world = True
        path = "/sdcard/files/minecraftWorlds/win64_test/level.dat"
        h.fs.seed(path, Source(3, lambda: BytesIO(b"abc")))
        report = h.launch.report(h.fs)
        self.assertEqual(report["save_files"], {path: 3})
        self.assertFalse(report["in_world"])

    def test_offline_http_returns_failure_to_original_guest_call(self):
        from unicorn.arm64_const import UC_ARM64_REG_X0

        from .jni import HTTP_REQUEST

        class OfflineHost(RecordingHost):
            def dispatch(self, name, a, b, c, d):
                if name == "test.failed":
                    self.failure = a, b, c, self.jni.strings[d], self.uc.reg_read(UC_ARM64_REG_X0 + 6)
                    return 0
                return super().dispatch(name, a, b, c, d)

        h = OfflineHost()
        j = h.jni
        j.http_failed = h.trap("test.failed")
        cls = j.clazz(HTTP_REQUEST)
        constructor = j.dispatch(
            "jni:33", j.env, cls, h.blob(b"<init>\0"), h.blob(b"(Landroid/content/Context;)V\0")
        )
        req = j.dispatch("jni:29", j.env, cls, constructor, 0)
        h.invoke(req, "setHttpUrl", "(Ljava/lang/String;)V", j.string("https://example.invalid/unused"))
        h.invoke(req, "doRequestAsync", "(J)V", 0x123456789)
        self.assertEqual(h.failure, (j.env, req, 0x123456789, "java.net.UnknownHostException", 1))

    def test_requires_ready_and_matching_callback(self):
        h = RecordingHost()
        h.tick()
        self.assertEqual(h.sent, [])
        h.jni.ready_at = h.jni.ticks
        h.tick()
        tid, env, receiver, message, callback = h.sent[0]
        self.assertEqual((tid, env, receiver), (1, h.jni.env, h.jni.activity))
        self.assertEqual(
            message,
            {"module_name": "__builtin__", "func_name": "eval", "args": [PROBE], "use_instance": False},
        )
        self.assertEqual(h.jni.objects[callback], CALLBACK)
        h.tick()
        self.assertEqual(len(h.sent), 1)
        h.invoke(callback, "Reject", "(I)V", 0xFFFFFFFF)
        self.assertEqual(h.launch.history[0]["code"], -1)
        h.tick()
        self.assertEqual(len(h.sent), 1)
        h.scheduler.now += SECOND
        h.tick()
        self.assertNotEqual(h.launch.pending, callback)
        with self.assertRaisesRegex(RuntimeError, "stale"):
            h.invoke(callback, "Reject", "(I)V", 0xFFFFFFFF)
        h.reply([42, "2.7.18"])
        self.assertEqual(h.launch.proof, {"answer": 42, "version": "2.7.18"})
        self.assertTrue(h.launch.done)
        self.assertFalse(h.launch.in_world)

    def test_reject_non_retryable(self):
        h = RecordingHost()
        h.jni.ready_at = 0
        h.tick()
        with self.assertRaisesRegex(RuntimeError, "rejected"):
            h.invoke(h.launch.pending, "Reject", "(I)V", 3)

    def test_wrong_answer_does_not_confirm_python(self):
        h = RecordingHost()
        h.jni.ready_at = 0
        h.tick()
        with self.assertRaisesRegex(RuntimeError, "unexpected guest"):
            h.reply(True)
        self.assertIsNone(h.launch.proof)

    def test_python_errors_are_summarized_without_guest_data(self):
        h = RecordingHost()
        j = h.jni
        actual = "Exception exceptions.ImportError raised.\nValue: No module named "
        for module in ("singletonMgr", "webview", "webview", "private-name"):
            h.invoke(
                j.activity,
                "postPyErrorDump",
                "(Ljava/lang/String;Ljava/lang/String;)V",
                j.string(actual + module + "\nprivate-path"),
                j.string("ignored"),
            )
        report = h.launch.report()
        self.assertEqual(report["import_errors"]["webview"], {"count": 2, "first_tick": 0})
        self.assertEqual(report["import_errors"]["other"]["count"], 1)
        self.assertNotIn("private", json.dumps([report, h.logs]))
        self.assertFalse(h.launch.done)

    def test_rejected_world_start_is_not_replayed(self):
        h = RecordingHost()
        h.jni.ready_at = 0
        h.launch.world = True
        h.tick()
        h.reply([42, "2.7.18"])
        h.tick()
        with self.assertRaisesRegex(RuntimeError, "refusing to replay"):
            h.invoke(h.launch.pending, "Reject", "(I)V", 0xFFFFFFFF)
        h.scheduler.now += SECOND
        h.tick()
        self.assertEqual(len(h.sent), 2)
        self.assertFalse(h.launch.in_world)

    def test_world_confirmation_does_not_repeat_start(self):
        h = RecordingHost()
        h.jni.ready_at = 0
        h.launch.world = True
        h.tick()
        h.reply([42, "2.7.18"])
        h.tick()
        request = h.sent[-1][3]
        self.assertEqual(request["func_name"], "execfile")
        self.assertEqual(request["args"][0], SCRIPT)
        self.assertGreater(h.fs.stat(SCRIPT).size, 0)
        self.assertFalse(h.launch.in_world)
        h.reply(None)
        h.tick()
        self.assertEqual(h.sent[-1][3]["args"], [IN_WORLD])
        h.reply(False)
        h.tick()
        self.assertIsNone(h.launch.pending)
        h.scheduler.now += SECOND
        h.tick()
        h.reply(True)
        self.assertTrue(h.launch.in_world)
        self.assertEqual(sum(m[3]["func_name"] == "execfile" for m in h.sent), 1)

    def hud_trial(self):
        from types import SimpleNamespace

        h = RecordingHost()
        h.angle = SimpleNamespace(info={"swaps": 7})
        h.jni.ready_at = 0
        h.launch.world = True
        h.launch.enable_hud()
        h.tick()
        h.reply([42, "2.7.13"])
        h.tick()
        h.reply(None)
        h.tick()
        self.assertEqual(h.sent[-1][3]["args"], [IN_WORLD])
        h.reply(True)
        self.assertTrue(h.launch.in_world)
        self.assertFalse(h.launch.done)
        h.tick()
        self.assertEqual(h.sent[-1][3]["args"], [HIDE_LAUNCHER])
        h.reply(True)
        h.tick()
        self.assertEqual(h.sent[-1][3]["args"], [HUD_STATUS])
        return h

    def test_hud_requires_gameplay_and_a_new_frame(self):
        h = self.hud_trial()
        for screen in (None, -1, "-1", "", "world_loading_progress_screen", "not_hud_screen"):
            h.reply(["123", screen])
            h.tick()
            self.assertFalse(h.launch.done)
            self.assertIsNone(h.launch.pending)
            h.scheduler.now += SECOND
            h.tick()
            self.assertEqual(h.sent[-1][3]["args"], [HUD_STATUS])
        h.reply(["123", "hud.hud_screen"])
        count = len(h.sent)
        h.tick()
        self.assertFalse(h.launch.done)
        h.angle.info.update(swaps=8, draws=1, uniform=True)
        h.tick()
        self.assertFalse(h.launch.done)
        h.angle.info.update(swaps=9, draws=2, uniform=False)
        h.tick()
        self.assertEqual(len(h.sent), count)
        self.assertTrue(h.launch.done)
        self.assertEqual(
            h.launch.report()["hud"],
            {"level_id": "123", "screen": "hud.hud_screen", "frame": 9, "launcher_hidden": True},
        )
        self.assertEqual(sum(m[3]["func_name"] == "execfile" for m in h.sent), 1)

    def test_settle_counts_only_swaps(self):
        from unittest.mock import patch

        h = self.hud_trial()

        def slow_frame(host):
            host.jni.ticks += 1
            if host.jni.ticks % 2 == 0:
                host.angle.info["swaps"] += 1

        with patch("tools.spike.apk_host.run.advance", side_effect=slow_frame) as advance:
            result = settle(h, 4)
            self.assertEqual(result["frames"], 4)
            self.assertGreater(advance.call_count, 4)
        with (
            patch("tools.spike.apk_host.run.advance"),
            self.assertRaisesRegex(RuntimeError, "not enough rendered"),
        ):
            settle(h, 2)
        with self.assertRaisesRegex(ValueError, "settle-frames"):
            run("not-used", "engine", until_world=True, angle="unused", settle_frames=3)

    def test_keyboard_needs_an_actual_pause_frame(self):
        from unittest.mock import patch

        from .jni import GAME_ACTIVITY, KEY_EVENT

        h = self.hud_trial()
        h.reply(["123", "hud_screen"])
        h.angle.info.update(swaps=8, draws=1, uniform=False)
        h.angle.frame = b"game"
        h.tick()
        h.jni.top_screen = "hud_screen"
        for event in ("onKeyDownNative", "onKeyUpNative"):
            h.jni.natives[GAME_ACTIVITY, event, "(JLandroid/view/KeyEvent;)Z"] = h.trap(event)
        actions = []

        def key_handler(name, entry, env, activity, ptr, key):
            self.assertEqual((entry, env, activity, ptr), (h.trap(name), h.jni.env, h.jni.activity, 789))
            self.assertEqual(h.jni.objects[key], KEY_EVENT)

            def query(method, slot=50):
                sig = b"()I" if slot == 50 else b"()J"
                ident = h.jni.dispatch(
                    "jni:33", env, h.jni.clazz(KEY_EVENT), h.blob(method + b"\0"), h.blob(sig + b"\0")
                )
                return h.jni.invoke(slot, key, ident, 0)

            self.assertEqual(query(b"getKeyCode"), 111)
            self.assertEqual(query(b"getSource"), 0x101)
            actions.append((query(b"getAction"), query(b"getDownTime", 53), query(b"getEventTime", 53)))
            return 1

        def frame(host):
            host.scheduler.now += 16_000_000
            host.angle.info["swaps"] += 1

        def paused(host):
            frame(host)
            host.jni.top_screen = "pause_screen"
            host.angle.frame = b"paused"

        h.call = key_handler
        with (
            patch("tools.spike.apk_host.run.advance", frame),
            self.assertRaisesRegex(RuntimeError, "not confirmed"),
        ):
            probe_pause(h, 789, {})
        self.assertEqual([k[0] for k in actions], [0, 1])
        self.assertEqual(actions[0][1], actions[1][1])
        self.assertEqual(actions[1][2] - actions[0][2], 16)
        self.assertIsNone(h.jni.key_event)
        self.assertNotIn(KEY_EVENT, h.jni.objects.values())
        report = {}
        with patch("tools.spike.apk_host.run.advance", paused):
            probe_pause(h, 789, report)
        self.assertEqual(report["screen"], "pause_screen")

    def test_hud_rejects_stale_screen_after_exit(self):
        h = self.hud_trial()
        with self.assertRaisesRegex(RuntimeError, "left world"):
            h.reply([None, "hud_screen"])
        self.assertFalse(h.launch.done)
        self.assertFalse(h.launch.in_world)

    def test_world_launcher_never_executes_a_stale_script(self):
        from io import BytesIO

        from .vfs import Source

        h = RecordingHost()
        h.jni.ready_at = 0
        h.launch.world = True
        h.fs.seed(SCRIPT, Source(3, lambda: BytesIO(b"old")))
        h.tick()
        h.reply([42, "2.7.18"])
        with self.assertRaisesRegex(RuntimeError, "differs"):
            h.tick()
        self.assertEqual(len(h.sent), 1)

    def test_config_snapshot_is_a_single_readonly_file(self):
        h = RecordingHost()
        data = json.dumps({"id": "demo_1", "name": "Example"}).encode()
        with TemporaryDirectory() as root:
            path = Path(root) / "input.json"
            path.write_bytes(data)
            self.assertEqual(mount_world_config(h.fs, path), "demo_1")
        self.assertEqual(h.fs.listdir(WORLDS), ["demo_1.json"])
        guest = WORLDS + "/demo_1.json"
        file = h.fs.open(guest)
        try:
            self.assertEqual(file.read_at(0, len(data)), data)
        finally:
            file.close()
        with self.assertRaises(OSError):
            h.fs.open(guest, OpenMode(write=True))
        self.assertFalse(h.fs.writable(guest))

    def test_invalid_world_id_cannot_escape_mount(self):
        h = RecordingHost()
        with self.assertRaisesRegex(ValueError, "requires --until-world"):
            run("not-used", "engine", world_config="not-used")
        with TemporaryDirectory() as root:
            path = Path(root) / "input.json"
            for bad in ("", "../escape", "a/b", "x\\y", "a" * 65, 42):
                path.write_text(json.dumps({"id": bad}), encoding="utf8")
                with self.assertRaisesRegex(ValueError, "invalid world id"):
                    mount_world_config(h.fs, path)

    @unittest.skipUnless(os.getenv("NL_WORLD_STORE"), "set NL_WORLD_STORE to the Win64 store probe")
    def test_native_agent_to_guest_world_request(self):
        h = RecordingHost()
        with TemporaryDirectory() as root:

            def store(method, **params):
                result = subprocess.run(
                    [os.environ["NL_WORLD_STORE"], root, method],
                    input=json.dumps(params),
                    text=True,
                    encoding="utf-8",
                    capture_output=True,
                    timeout=30,
                    check=True,
                )
                return json.loads(result.stdout)

            store("world.create", id="win64_local", name="Win64 Test", seed="438")
            config = store("world.configure", id="win64_local", difficulty="hard")["world"]
            item = next(w for w in store("world.list")["worlds"] if w["id"] == "win64_local")
            self.assertTrue(item["configured"])
            self.assertFalse(item["created"])
            path = Path(root) / "nl/worlds/win64_local.json"
            h.launch.world_id = mount_world_config(h.fs, path)
        h.jni.ready_at = 0
        h.launch.world = True
        h.tick()
        h.reply([42, "2.7.13"])
        h.tick()
        globals_ = h.sent[-1][3]["args"][1]
        self.assertEqual(globals_["NL_CONFIG"]["world_id"], "win64_local")
        guest = h.fs.open(globals_["WORLDS_DIR"] + "/win64_local.json")
        try:
            snapshot = json.loads(guest.read_at(0, guest.stat().size))
        finally:
            guest.close()
        self.assertEqual(snapshot, config)
        self.assertEqual((snapshot["seed"], snapshot["difficulty"]), ("438", "hard"))

    @unittest.skipUnless(os.getenv("NL_HUD_PROBE"), "opt into the long gameplay UI test")
    def test_real_hud(self):
        report = run(
            os.environ["NL_ENGINE_APK"],
            "engine",
            angle=os.environ["NL_ANGLE"],
            native_libc=os.environ["NL_NATIVE_LIBC"],
            fast=True,
            until_hud=True,
        )
        self.assertEqual(report.get("paused"), "hud ready", report.get("blocked"))
        self.assertTrue(report["offline"]["in_world"])
        self.assertEqual(report["offline"]["hud"]["frame"], report["graphics"]["swaps"])
        self.assertFalse(report["graphics"]["uniform"])
        self.assertEqual(sum(r["step"] == "start_world" for r in report["offline"]["requests"]), 1)

    def test_goal_validation(self):
        for flags in (
            {"until_python": True},
            {"until_hud": True},
            {"until_pause": True},
            {"until_hud": True, "until_world": True, "angle": "x"},
            {"until_interpreter": True, "until_world": True, "angle": "x"},
            {"until_python": True, "until_ready": True, "angle": "x"},
            {"until_world": True, "ticks": 10, "angle": "x"},
        ):
            with self.assertRaisesRegex(ValueError, "--until-python"):
                run("not-used", "engine", **flags)

    @unittest.skipUnless(
        os.getenv("NL_PYTHON_PROBE"), "set NL_PYTHON_PROBE to opt into the long engine test"
    )
    def test_real_guest(self):
        report = run(
            os.environ["NL_ENGINE_APK"],
            "engine",
            angle=os.environ["NL_ANGLE"],
            native_libc=os.getenv("NL_NATIVE_LIBC"),
            until_python=True,
        )
        self.assertTrue(report["engine_ready"], report.get("blocked"))
        self.assertEqual(report["paused"], "python ready", report.get("blocked"))
        self.assertEqual(report["offline"]["probe"]["answer"], 42)
        self.assertTrue(report["offline"]["probe"]["version"])
        self.assertNotIn("singletonMgr", report["offline"]["import_errors"])
        self.assertNotIn("webview", report["offline"]["import_errors"])
