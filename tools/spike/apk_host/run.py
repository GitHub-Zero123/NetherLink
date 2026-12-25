"""Run targeted Android native entry points directly from a trusted APK."""

import argparse
import json
import sys
import time
from pathlib import Path
from zipfile import BadZipFile, ZipFile

# Keep direct invocation from the repository root working as well as package imports.
if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    __package__ = "apk_host"

from . import arm64
from .adapters import prompt_retry
from .angle import HEIGHT, WIDTH, Angle
from .arm64 import UC_ARM64_REG_LR, UC_ARM64_REG_PC
from .assets import AssetProvider
from .heap import BASE as HEAP_BASE
from .interpreter import inspect_interpreter
from .jni import HTTP_FAILED
from .loader import load
from .native import png
from .offline import DEFAULT_WORLD, ENTRY, OfflineLaunch, mount_world_config
from .runtime import Host
from .vfs import FileSystem

# Omit optional profiler startup and its consumers together, in guest relocations only.
TRACY = {
    "___tracy_connected",  # C client used by the embedded Python object allocator
    "_ZN5tracy15StartupProfilerEv",
    "_ZN5tracy11GetProfilerEv",
    "_ZN5tracy16ShutdownProfilerEv",
    "_ZN5tracy13SetThreadNameEPKc",
    "_ZN5tracy21SetThreadNameWithHintEPKci",
}

MAX_TICKS = 1200
POLL_BUDGET = 40

PROFILES = {
    "engine": (
        "libminecraftpe.so",
        "com/mojang/minecraftpe/MainActivity",
        ["nativeGetGameSemVerString", "nativeGetEngineVersion"],
    ),
    "agent": (
        "libnetherlink_agent.so",
        "dev/netherlink/agent/NativeAgent",
        ["version", "abi", "status"],
    ),
}


def run(
    apk,
    profile,
    activity=False,
    probe=False,
    angle=None,
    frame=None,
    ticks=None,
    *,
    fs: FileSystem | None = None,
    assets: AssetProvider | None = None,
    native_libc=None,
    dynarmic=None,
    jit_cache=None,
    fast=False,
    on_missing=None,
    until_ready=False,
    until_interpreter=False,
    until_python=False,
    until_world=False,
    until_hud=False,
    until_pause=False,
    settle_frames=0,
    world_config=None,
    progress=None,
):
    goals = [
        name
        for name, enabled in (
            ("ready", until_ready),
            ("interpreter", until_interpreter),
            ("python", until_python),
            ("world", until_world),
            ("hud", until_hud),
            ("pause", until_pause),
        )
        if enabled
    ]
    if goals and (len(goals) > 1 or not angle or ticks is not None):
        raise ValueError(
            "choose one of --until-ready, --until-interpreter, --until-python, --until-world, --until-hud or --until-pause "
            "with --angle, without --ticks"
        )
    if ticks is not None and (not angle or not 1 <= ticks <= MAX_TICKS):
        raise ValueError(f"--ticks requires --angle and a target in 1..{MAX_TICKS}")
    if settle_frames and (not (until_hud or until_pause) or not 1 <= settle_frames <= MAX_TICKS):
        raise ValueError(f"--settle-frames requires --until-hud or --until-pause and 1..{MAX_TICKS}")
    if world_config is not None and not (until_world or until_hud or until_pause):
        raise ValueError("--world-config requires --until-world, --until-hud or --until-pause")
    if dynarmic and (native_libc or fast):
        raise ValueError("--dynarmic replaces --native-libc and --fast")
    if jit_cache and not dynarmic:
        raise ValueError("--jit-cache requires --dynarmic")
    if fast and not native_libc:
        raise ValueError("--fast requires --native-libc")
    if frame and not angle:
        raise ValueError("--frame requires --angle")
    if angle:
        probe = True
    if (activity or probe) and profile != "engine":
        raise ValueError("activity and probe require engine profile")
    with ZipFile(apk) as archive:
        graphics = Angle(angle) if angle else None
        try:
            result = bootstrap(
                archive,
                profile,
                activity,
                probe,
                graphics,
                ticks,
                fs=fs,
                assets=assets,
                native_libc=native_libc,
                dynarmic=dynarmic,
                jit_cache=jit_cache,
                fast=fast,
                on_missing=on_missing,
                goal=goals[0] if goals else None,
                settle_frames=settle_frames,
                world_config=world_config,
                progress=progress,
            )
            if graphics and frame and graphics.frame:
                with Path(frame).open("xb") as out:
                    out.write(png(graphics.frame, WIDTH, HEIGHT))
                result["frame"] = str(frame)
            return result
        finally:
            if graphics:
                graphics.close()


def bootstrap(
    apk,
    profile,
    activity,
    probe,
    graphics=None,
    ticks=None,
    *,
    fs=None,
    assets=None,
    native_libc=None,
    dynarmic=None,
    jit_cache=None,
    until_ready=False,
    fast=False,
    on_missing=None,
    goal=None,
    settle_frames=0,
    world_config=None,
    progress=None,
):
    host = Host(
        TRACY if probe else (),
        fs=fs,
        assets=assets,
        native_libc=native_libc,
        dynarmic=dynarmic,
        jit_cache=jit_cache,
    )
    host.on_missing = on_missing
    if until_ready:
        goal = "ready"
    host.until_ready = goal is not None
    if progress:
        host.scheduler.progress = progress
    try:
        if fast:
            if not native_libc:
                raise ValueError("--fast requires --native-libc")
            host.native_libc.enable_block_budget()
        world_id = (
            mount_world_config(host.fs, world_config) if world_config is not None else DEFAULT_WORLD
        )
        return _bootstrap(
            host, apk, profile, activity, probe, graphics, ticks, goal, world_id, settle_frames
        )
    finally:
        try:
            if host.native_libc:
                host.native_libc.close()
        finally:
            host.file_api.close_all()


def advance(host):
    previous = host.scheduler.now
    graphics = host.angle
    swaps = graphics.info["swaps"] if graphics else 0
    host.resume_worker()
    if graphics and graphics.info["swaps"] > swaps:
        host.scheduler.finish_frame(previous)


def settle(host, count):
    """Wait for real swaps, not polls: the first HUD can precede the terrain."""
    start = time.perf_counter()
    first = host.angle.info["swaps"]
    for _ in range(count * 2 + 64):
        advance(host)
        frames = host.angle.info["swaps"] - first
        if frames >= count:
            elapsed = time.perf_counter() - start
            return {"frames": frames, "seconds": elapsed, "fps": frames / elapsed}
    raise RuntimeError("not enough rendered frames after HUD")


def probe_pause(host, activity, report):
    """A native key handler accepting the event does not prove the game reacted."""
    jni = host.jni
    if not (jni.launch and jni.launch.done and jni.launch.hud and jni.launch.hud["frame"]):
        raise RuntimeError("keyboard probe requires a rendered HUD")
    if jni.top_screen == "pause_screen":
        raise RuntimeError("already paused before keyboard probe")
    initial = host.angle.frame
    down = host.scheduler.now // 1_000_000
    report["key"] = "Escape"
    report["sent_at"] = jni.ticks
    report["down"] = jni.escape_event(activity, down, release=False)
    advance(host)
    report["up"] = jni.escape_event(activity, down, release=True)
    # The native screen name changes before the menu finishes fading in.
    first_pause = None
    for _ in range(180):
        advance(host)
        if jni.top_screen != "pause_screen":
            first_pause = None
            continue
        if first_pause is None:
            first_pause = host.angle.info["swaps"]
        if (
            host.angle.info["swaps"] >= first_pause + 24
            and host.angle.info.get("uniform") is False
            and host.angle.frame != initial
        ):
            report["screen"] = jni.top_screen
            report["frame"] = host.angle.info["swaps"]
            return
    raise RuntimeError("pause screen not confirmed after Escape")


def _bootstrap(
    host,
    apk,
    profile,
    activity,
    probe,
    graphics,
    ticks,
    goal=None,
    world_id=DEFAULT_WORLD,
    settle_frames=0,
):
    host.angle = graphics
    jni = host.jni
    name, owner, methods = PROFILES[profile]
    libraries = load(host, apk, name)
    lib = libraries[-1]
    host.rpc_entry = lib.exports.get(ENTRY)
    jni.http_failed = next((s.exports[HTTP_FAILED] for s in libraries if HTTP_FAILED in s.exports), None)
    if goal in ("python", "world", "hud", "pause"):
        jni.launch = OfflineLaunch(lib.exports[ENTRY], world=goal != "python", world_id=world_id)
        if goal in ("hud", "pause"):
            jni.launch.enable_hud()
    result = {
        "libraries": [s.name for s in libraries],
        "relocations": sum(s.relocations for s in libraries),
    }
    result["constructors"] = sum(len(s.constructors) for s in libraries)
    version = host.call("JNI_OnLoad", lib.exports["JNI_OnLoad"], jni.vm, 0)
    if version not in (0x10004, 0x10006):
        raise RuntimeError(f"JNI_OnLoad returned {version:#x}")
    result["JNI_OnLoad"] = hex(version)
    for method in methods:
        symbol = f"Java_{owner.replace('/', '_')}_{method}"
        receiver = jni.activity if profile == "engine" else jni.clazz(owner)
        handle = host.call(method, lib.exports[symbol], jni.env, receiver)
        result[method] = jni.strings[handle]
    if activity or probe:
        entry = lib.exports["Java_com_google_androidgamesdk_GameActivity_initializeNativeCode"]
        paths = [jni.string(s) for s in ("/data/files", "/sdcard/files", "/sdcard/obb")]
        result["activity"] = host.call(
            "initializeNativeCode", entry, jni.env, jni.activity, *paths, jni.assets, 0, jni.config
        )
        result["registered"] = [list(key) for key in jni.natives]
        if (
            not result["activity"]
            or 2 not in host.scheduler.threads
            or not host.scheduler.threads[2].slices
        ):
            raise RuntimeError("activity did not complete its worker handshake")
        result["worker"] = hex(host.scheduler.threads[2].entry)
    if probe:
        result["lifecycle"] = []
        jni.ui_entry = lib.exports.get(
            "Java_com_mojang_minecraftpe_MainActivity_nativeRunNativeCallbackOnUiThread"
        )
        try:
            # The ordinary onCreate calls these static native registration methods.
            for cls in ("CocosUIKeyboard", "CocosUIMTextFont", "CocosWebView", "Photo", "CCLive"):
                method = "nativeRegisterClass" if cls == "CocosUIMTextFont" else "NativeRegisterClass"
                symbol = f"Java_com_mojang_minecraftpe_{cls}_{method}"
                if symbol in lib.exports:
                    host.call(
                        symbol, lib.exports[symbol], jni.env, jni.clazz("com/mojang/minecraftpe/" + cls)
                    )
            host.resume_worker()
            # Android MainActivity.onCreate calls this once the game thread has
            # published the activity. Let the APK select its own asset list.
            copy_assets = lib.exports.get(
                "Java_com_mojang_minecraftpe_MainActivity_nativeCopyInnerAsset"
            )
            if copy_assets:
                host.call("nativeCopyInnerAsset", copy_assets, jni.env, jni.activity)
            if goal in ("interpreter", "python", "world", "hud", "pause"):
                OfflineLaunch.check_assets(host.fs)
            for event, signature, params in [
                ("onStartNative", "(J)V", ()),
                ("onResumeNative", "(J)V", ()),
                ("onSurfaceCreatedNative", "(JLandroid/view/Surface;)V", (host.surface,)),
                (
                    "onSurfaceChangedNative",
                    "(JLandroid/view/Surface;III)V",
                    (host.surface, 1, 1280, 720),
                ),
                ("onWindowFocusChangedNative", "(JZ)V", (1,)),
            ]:
                fn = jni.natives["com/google/androidgamesdk/GameActivity", event, signature]
                host.call(event, fn, jni.env, jni.activity, result["activity"], *params)
                result["lifecycle"].append(event)
            # Empty ALooper polls are not Android ticks. Allow startup slack but
            # bound the run if the activity never begins calling tick().
            budget = 4096 if host.until_ready else POLL_BUDGET + (ticks or 0)
            next_inspection = 0
            for _ in range(budget):
                advance(host)
                if jni.launch is not None and jni.launch.done:
                    if host.scheduler.progress:
                        host.scheduler.progress(host)
                    if settle_frames:
                        result["settle"] = settle(host, settle_frames)
                    if goal == "pause":
                        result["keyboard"] = {}
                        probe_pause(host, result["activity"], result["keyboard"])
                    result["paused"] = {
                        "world": "in world",
                        "hud": "hud ready",
                        "pause": "pause screen",
                        "python": "python ready",
                    }[goal]
                    break
                if jni.ready_at is not None:
                    if goal == "ready":
                        result["paused"] = "engine ready"
                        break
                    if goal == "interpreter" and jni.ticks >= next_inspection:
                        next_inspection = jni.ticks + 32
                        info = inspect_interpreter(host)
                        if info and "clientlevel" in info["loaded"]:
                            result["interpreter"] = info
                            result["paused"] = "interpreter loaded"
                            break
                if ticks is not None and jni.ticks >= ticks:
                    result["paused"] = "tick target reached"
                    break
            else:
                result["paused"] = "poll budget"
                if jni.launch and jni.ready_at is not None:
                    raise RuntimeError(f"offline launch budget exhausted at {jni.launch.stage}")
                if goal == "interpreter" and jni.ready_at is not None:
                    raise RuntimeError("guest interpreter not observed")
                if host.until_ready:
                    raise RuntimeError("engine readiness not observed")
                if ticks is not None:
                    raise RuntimeError("tick target not reached")
        except (*arm64.errors, KeyError, ValueError, TypeError) as exc:
            result["blocked"] = str(exc)
            result["pc"] = hex(host.uc.reg_read(UC_ARM64_REG_PC))
            result["lr"] = hex(host.uc.reg_read(UC_ARM64_REG_LR))
        result["overrides"] = sorted(name for name in host.overrides if host.calls[name])
        if graphics:
            result["graphics"] = graphics.info
        result["asset_copies"] = host.asset_copies
        result["filesystem"] = {
            "volumes": host.fs.usage(),
            "written": host.file_api.bytes_written,
            "space_queries": host.space_queries,
        }
        result["events"] = host.events
        result["ticks"] = jni.ticks
        result["engine_ready"] = jni.ready_at is not None
        if jni.launch:
            result["offline"] = jni.launch.report(host.fs)
            if jni.ready_at is not None and not jni.launch.proof:
                result["interpreter"] = inspect_interpreter(host)
        result["ready_at_tick"] = jni.ready_at
        result["top_screen"] = jni.top_screen
        result["heap"] = host.heap.stats()
        result["guest_ms"] = (host.scheduler.now - host.scheduler.start) // 1_000_000
        result["signature_checks"] = jni.verification_results
        result["assets"] = host.asset_reads
        result["asset_opens"] = sum(size is not None for _, size in host.asset_reads)
        result["threads"] = host.scheduler.states()
    result["cpu_backend"] = host.cpu_backend
    if host.cpu_backend == "dynarmic":
        result["jit"] = host.uc.stats()
    if host.native_libc:
        result["native_calls"] = host.native_libc.counts()
        host.calls.update(result["native_calls"])
        result["heap_fast_dispatch"] = sum(result["native_calls"].get(k, 0) for k in ("malloc", "free"))
    result.update(
        method_lookups=len(jni.methods),
        distinct_calls=len(set(jni.invoked)),
        invoked=jni.invoked,
        classes=list(jni.classes),
        methods=list(jni.methods),
        logs=host.logs,
        calls=host.calls,
    )
    return result


class Progress:
    """Rate-limited status even when a single activity tick parses hundreds of files."""

    def __init__(self, emit):
        self.emit = emit
        self.start = self.next_at = time.monotonic()
        self.stage = None

    def __call__(self, host):
        now = time.monotonic()
        launch = host.jni.launch
        stage = launch.stage if launch and host.jni.ready_at is not None else "bootstrap"
        if now < self.next_at and self.stage == stage:
            return
        # A subsequent long resource load must not hide a completed probe
        # or the fact that the one-shot world request was accepted.
        self.stage = stage
        self.next_at = now + 10
        self.emit(
            {
                "elapsed_s": int(now - self.start),
                "ticks": host.jni.ticks,
                "thread": host.thread,
                "assets": len(host.asset_reads),
                "swaps": host.angle.info["swaps"] if host.angle else 0,
                "heap_reuses": host.heap.reused,
                "heap_mapped_bytes": host.heap.end - HEAP_BASE,
                "engine_ready": host.jni.ready_at is not None,
                "stage": stage,
                "probe": launch.proof if launch else None,
                "in_world": bool(launch and launch.in_world),
                "top_screen": host.jni.top_screen,
                "hud": launch.hud.copy() if launch and launch.hud else None,
            }
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", choices=PROFILES)
    parser.add_argument("apk")
    parser.add_argument(
        "--activity", action="store_true", help="initialize GameActivity and wait for worker ready"
    )
    parser.add_argument(
        "--probe", action="store_true", help="continue worker until first unsupported operation"
    )
    parser.add_argument("--angle", help="trusted directory of Windows x64 ANGLE DLLs; implies --probe")
    parser.add_argument("--frame", help="save latest offscreen frame as a new PNG")
    parser.add_argument(
        "--ticks",
        type=int,
        help=f"stop after N MainActivity.tick callbacks (1..{MAX_TICKS}, requires --angle)",
    )
    parser.add_argument("--dynarmic", help="trusted x64 nl_guest_dynarmic.dll, instead of Unicorn")
    parser.add_argument("--jit-cache", help="private trusted directory for Dynarmic optimized code")
    parser.add_argument("--native-libc", help="trusted Win64 guest libc accelerator DLL")
    parser.add_argument(
        "--fast", action="store_true", help="schedule at basic block boundaries (requires new Win64 DLL)"
    )
    parser.add_argument(
        "--until-ready",
        action="store_true",
        help="run until setRuntimeMsg reports engineIsReady (requires --angle)",
    )
    parser.add_argument(
        "--retry-imports", action="store_true", help="pause on missing adapters for interactive reload"
    )
    parser.add_argument("--progress", action="store_true", help="periodic JSON status on stderr")
    parser.add_argument(
        "--until-interpreter",
        action="store_true",
        help="check guest CPython modules without issuing RPCs (requires --angle)",
    )
    parser.add_argument(
        "--until-python",
        action="store_true",
        help="wait for a verified game Python reply (requires --angle)",
    )
    parser.add_argument(
        "--until-world",
        action="store_true",
        help="launch an isolated offline test world and confirm it via game Python",
    )
    parser.add_argument(
        "--until-hud",
        action="store_true",
        help="wait for a confirmed level, gameplay UI and a subsequent frame",
    )
    parser.add_argument(
        "--until-pause",
        action="store_true",
        help="after the HUD, send Escape and wait for the game to display the pause menu",
    )
    parser.add_argument(
        "--settle-frames",
        type=int,
        default=0,
        help="capture extra swaps after HUD before pausing or saving a frame",
    )
    parser.add_argument(
        "--world-config",
        type=Path,
        help="mount one native agent_core world JSON read-only (requires --until-world, --until-hud or --until-pause)",
    )
    args = parser.parse_args()
    try:
        report = run(
            args.apk,
            args.profile,
            args.activity,
            args.probe,
            args.angle,
            args.frame,
            args.ticks,
            native_libc=args.native_libc,
            dynarmic=args.dynarmic,
            jit_cache=args.jit_cache,
            fast=args.fast,
            on_missing=prompt_retry if args.retry_imports else None,
            until_ready=args.until_ready,
            until_interpreter=args.until_interpreter,
            until_python=args.until_python,
            until_world=args.until_world,
            until_hud=args.until_hud,
            until_pause=args.until_pause,
            settle_frames=args.settle_frames,
            world_config=args.world_config,
            progress=Progress(lambda item: print(json.dumps(item), file=sys.stderr, flush=True))
            if args.progress
            else None,
        )
        print(json.dumps(report, indent=2))
        if "blocked" in report:
            sys.exit(2)
    except (*arm64.errors, KeyError, ValueError, OSError, BadZipFile) as error:
        sys.exit(str(error))
