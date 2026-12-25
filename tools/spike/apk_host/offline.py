"""Tick-driven nativeJsCall client for the offline dev launcher. No host eval."""

import json
import re
import struct
from io import BytesIO
from pathlib import Path, PurePosixPath

from .memory_volume import MemoryVolume
from .vfs import Source

ENTRY = "Java_com_mojang_minecraftpe_MainActivity_nativeJsCall"
CALLBACK = "com/facebook/react/bridge/Callback"
PROBE = "[6 * 7, __import__('sys').version.split()[0]]"
LEVEL_ID = "__import__('clientlevel').get_level_id()"
IN_WORLD = LEVEL_ID + " not in (None, -1, '-1', '')"
# Match nl_runtime._sync_launcher_scene: hide only the known launcher scene,
# after entry. A fresh guest RPC must still verify that loading has finished.
HIDE_LAUNCHER = (
    "(lambda scene: scene is not None and scene.getName() == 'launcher_scene' "
    "and scene.setVisible(False) is None)"
    "(getattr(__import__('sys').modules.get('launcher.launcher'), 'base_scene', None))"
)
HUD_STATUS = (
    "(lambda level: [level, __import__('mod.client.extraClientApi', "
    "fromlist=['GetTopUI']).GetTopUI()] if level not in (None, -1, '-1', '') "
    "else [None, None])(" + LEVEL_ID + ")"
)
HUD_SCREENS = ("hud_screen", "in_game_play_screen")
SESSION = "/data/files/nl/win64"
SCRIPT = SESSION + "/start_world.py"
WORLDS = "/data/files/nl/worlds"
DEFAULT_WORLD = "win64_test"
DATA_ROOTS = ("/sdcard/files", "/data/files")
SECOND = 1_000_000_000


def request(method, *args):
    # Same JSON envelope as Android OfflineLauncher.rpc().
    return json.dumps(
        {"module_name": "__builtin__", "func_name": method, "args": args, "use_instance": False},
        separators=(",", ":"),
    )


def mount_world_config(fs, path):
    """Mount one native agent_core snapshot, never its containing Windows directory."""
    limit = 1 << 20
    with Path(path).open("rb") as file:
        data = file.read(limit + 1)
    if len(data) > limit:
        raise ValueError("world config exceeds 1 MiB")
    config = json.loads(data.decode("utf-8"))
    world_id = config.get("id") if isinstance(config, dict) else None
    # Match agent_core's isWorldId; never use a guest-supplied host path.
    if not isinstance(world_id, str) or not re.fullmatch(r"[a-zA-Z0-9_-][a-zA-Z0-9_.-]{0,63}", world_id):
        raise ValueError("invalid world id in agent config")
    volume = MemoryVolume(0)
    volume.seed(PurePosixPath(world_id + ".json"), Source(len(data), lambda: BytesIO(data)))
    fs.mount(WORLDS, volume, readonly=True)
    return world_id


def world_request(fs, world_id):
    # Use the project's existing launcher. Never put host paths into the guest.
    script = (
        Path(__file__).resolve().parents[3]
        / "android/app/src/main/resources/netherlink/nl_start_world.py"
    )
    try:
        data = script.read_bytes()
        fs.seed(SCRIPT, Source(len(data), lambda: BytesIO(data)))
        # A persistent volume can retain an older session script. Do not
        # execute an unrelated file when the seed operation preserved it.
        file = fs.open(SCRIPT)
        try:
            if file.stat().size != len(data) or file.read_at(0, len(data)) != data:
                raise RuntimeError("guest world launcher differs from repository script")
        finally:
            file.close()
    except OSError as error:
        raise RuntimeError(f"cannot stage guest world launcher: {error}") from error
    config = {
        "DATA_ROOTS": DATA_ROOTS,
        "SESSION_DIR": SESSION,
        "WORLDS_DIR": WORLDS,
        "NL_CONFIG": {
            "world_id": world_id,
            "world_name": "NetherLink Win64",
            "behavior_packs": [],
            "resource_packs": [],
        },
    }
    return request("execfile", SCRIPT, config)


class OfflineLaunch:
    @staticmethod
    def check_assets(fs):
        # Unlike ordinary resource lookups, this file is required via fopen.
        path = "/data/files/games/com.netease/vanilla.mcp"
        try:
            info = fs.stat(path)
        except OSError as exc:
            raise RuntimeError(f"nativeCopyInnerAsset did not install {path}") from exc
        if info.directory or info.size == 0:
            raise RuntimeError("invalid vanilla.mcp in guest storage")

    def __init__(self, entry, *, world=False, world_id=DEFAULT_WORLD):
        self.entry = entry
        self.world = world
        self.world_id = world_id
        self.stage = "probe"
        self.pending = None
        self.next_try = 0
        self.attempts = 0
        self.history = []
        self.proof = None
        self.in_world = False
        self.import_errors = {}
        self.hud = None

    def enable_hud(self):
        if not self.world or self.stage != "probe" or self.pending:
            raise ValueError("HUD mode must be enabled before a world launch")
        self.hud = {"level_id": None, "screen": None, "launcher_hidden": None, "frame": None}

    def python_error(self, tick, message):
        # Keep a bounded diagnostic, not the dump (may include paths and user data).
        prefix = "Exception exceptions.ImportError raised.\nValue: No module named "
        if not message.startswith(prefix):
            return
        module = message[len(prefix) :].partition("\n")[0].strip()
        if module not in ("singletonMgr", "webview"):
            module = "other"
        error = self.import_errors.setdefault(module, {"first_tick": tick, "count": 0})
        error["count"] += 1

    @property
    def done(self):
        return self.stage == "done"

    def tick(self, jni):
        if jni.ready_at is None or self.done or self.pending is not None:
            return 0
        if self.stage == "wait_frame":
            info = jni.host.angle.info
            if (
                info["swaps"] > self.before_frame
                and info.get("draws", 0) > self.before_draws
                and info.get("uniform") is False
            ):
                self.hud["frame"] = info["swaps"]
                self.stage = "done"
                jni.pause_probe()
            return 0
        now = jni.host.scheduler.now
        if now < self.next_try:
            return 0
        if self.stage == "start_world":
            message = world_request(jni.host.fs, self.world_id)
        else:
            expression = {
                "probe": PROBE,
                "confirm_in_world": IN_WORLD,
                "hide_launcher": HIDE_LAUNCHER,
                "confirm_hud": HUD_STATUS,
            }[self.stage]
            message = request("eval", expression)
        self.attempts += 1
        self.pending = jni.host.alloc(8)
        jni.objects[self.pending] = CALLBACK
        self.history.append({"step": self.stage, "sent_at": jni.ticks})
        # Same guest thread and stack that called MainActivity.tick(). Do not
        # recursively enter Unicorn, or overwrite the parked UI thread's context.
        return jni.host.tail_call(self.entry, jni.env, jni.activity, jni.string(message), self.pending)

    def complete(self, jni, receiver, name, sig, argv):
        if receiver != self.pending or not self.pending:
            raise RuntimeError("stale nativeJsCall callback")
        code = struct.unpack("<i", struct.pack("<I", next(argv) & 0xFFFFFFFF))[0]
        record = self.history[-1]
        record.update(code=code, received_at=jni.ticks)
        # Keep the in-flight guard until the callback has been validated.
        # Invalid or errored results must never cause a second world launch.
        if (name, sig) == ("Reject", "(I)V"):
            record["rejected"] = True
            if code != -1:
                raise RuntimeError(f"{self.stage}: nativeJsCall rejected ({code})")
            self.retry(jni)
            return
        if (name, sig) != ("Result", "(ILjava/lang/String;)V"):
            raise RuntimeError(f"unsupported nativeJsCall callback {name}{sig}")
        if code != 0:
            raise RuntimeError(f"{self.stage}: guest Python returned error {code}")
        response = json.loads(jni.strings[next(argv)])
        if not isinstance(response, dict) or "ret" not in response:
            raise RuntimeError("missing nativeJsCall result")
        value = response["ret"]
        if self.stage == "probe":
            if not (
                isinstance(value, list)
                and len(value) == 2
                and type(value[0]) is int
                and value[0] == 42
                and isinstance(value[1], str)
                and re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+[a-zA-Z0-9+.-]{0,16}", value[1])
            ):
                raise RuntimeError("unexpected guest Python probe result")
            self.proof = {"answer": value[0], "version": value[1]}
            self.stage = "start_world" if self.world else "done"
        elif self.stage == "start_world":
            # Never replay an accepted play_world. Only poll for confirmation.
            if value is not None:
                raise RuntimeError("unexpected execfile result")
            self.stage = "confirm_in_world"
        elif self.stage == "confirm_in_world":
            if value is False:
                self.retry(jni)
                return
            if value is not True:
                raise RuntimeError("unexpected world confirmation result")
            self.in_world = True
            self.stage = "hide_launcher" if self.hud is not None else "done"
        elif self.stage == "hide_launcher":
            if not isinstance(value, bool):
                raise RuntimeError("unexpected launcher visibility result")
            self.hud["launcher_hidden"] = value
            self.stage = "confirm_hud"
        elif self.stage == "confirm_hud":
            if not isinstance(value, list) or len(value) != 2:
                raise RuntimeError("unexpected level and UI result")
            level, screen = value
            if level in (None, -1, "-1", ""):
                self.in_world = False
                raise RuntimeError("left world before the HUD appeared")
            if type(level) not in (int, str):
                raise RuntimeError("unexpected level identifier")
            self.hud["level_id"] = level
            if not isinstance(screen, str) or screen.rsplit(".", 1)[-1] not in HUD_SCREENS:
                self.retry(jni)
                return
            self.hud["screen"] = screen
            self.before_frame = jni.host.angle.info["swaps"]
            self.before_draws = jni.host.angle.info.get("draws", 0)
            self.stage = "wait_frame"
        else:
            raise RuntimeError("unexpected launch stage")
        self.pending = None
        self.attempts = 0
        self.next_try = 0
        if self.done:
            jni.pause_probe()

    def retry(self, jni):
        # Match Android's one-shot launch: do not submit play_world twice,
        # even if the receiver claims it rejected the first attempt.
        if self.stage == "start_world":
            raise RuntimeError("world launch rejected; refusing to replay execfile")
        if self.attempts >= (300 if self.stage in ("confirm_in_world", "confirm_hud") else 60):
            raise RuntimeError(f"{self.stage}: retry limit exceeded")
        self.pending = None
        self.next_try = jni.host.scheduler.now + SECOND

    def world_files(self, fs):
        # A created save is useful evidence even when level confirmation
        # times out. It is not itself evidence of entering the world.
        result = {}
        for root in DATA_ROOTS:
            folder = f"{root}/minecraftWorlds/{self.world_id}"
            for name in ("level.dat", "db/CURRENT"):
                try:
                    meta = fs.stat(f"{folder}/{name}")
                except OSError:
                    continue
                if not meta.directory:
                    result[f"{folder}/{name}"] = meta.size
        return result

    def report(self, fs=None):
        report = {
            "stage": self.stage,
            "pending": self.pending is not None and "received_at" not in self.history[-1],
            "probe": self.proof,
            "in_world": self.in_world,
            "world_id": self.world_id if self.world else None,
            "requests": self.history,
            "import_errors": self.import_errors,
        }
        if self.hud is not None:
            report["hud"] = self.hud.copy()
        if self.world and fs is not None:
            report["save_files"] = self.world_files(fs)
        return report
