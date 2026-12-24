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

from unicorn import UcError
from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC

from .angle import HEIGHT, WIDTH, Angle
from .assets import AssetProvider
from .loader import load
from .native import png
from .runtime import Host
from .vfs import FileSystem

# Omit optional profiler startup and its consumers together, in guest relocations only.
TRACY = {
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
    until_ready=False,
    progress=None,
):
    if until_ready and (not angle or ticks is not None):
        raise ValueError("--until-ready requires --angle and cannot be combined with --ticks")
    if ticks is not None and (not angle or not 1 <= ticks <= MAX_TICKS):
        raise ValueError(f"--ticks requires --angle and a target in 1..{MAX_TICKS}")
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
                until_ready=until_ready,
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
    until_ready=False,
    progress=None,
):
    host = Host(TRACY if probe else (), fs=fs, assets=assets, native_libc=native_libc)
    host.until_ready = until_ready
    if progress:
        host.scheduler.progress = progress
    try:
        return _bootstrap(host, apk, profile, activity, probe, graphics, ticks)
    finally:
        try:
            if host.native_libc:
                host.native_libc.close()
        finally:
            host.file_api.close_all()


def _bootstrap(host, apk, profile, activity, probe, graphics, ticks):
    host.angle = graphics
    jni = host.jni
    name, owner, methods = PROFILES[profile]
    libraries = load(host, apk, name)
    lib = libraries[-1]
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
            for _ in range(budget):
                previous = host.scheduler.now
                swaps = graphics.info["swaps"] if graphics else 0
                host.resume_worker()
                if graphics and graphics.info["swaps"] > swaps:
                    host.scheduler.finish_frame(previous)
                if host.until_ready and jni.ready_at is not None:
                    result["paused"] = "engine ready"
                    break
                if ticks is not None and jni.ticks >= ticks:
                    result["paused"] = "tick target reached"
                    break
            else:
                result["paused"] = "poll budget"
                if host.until_ready:
                    raise RuntimeError("engine readiness not observed")
                if ticks is not None:
                    raise RuntimeError("tick target not reached")
        except (RuntimeError, UcError, KeyError, ValueError, TypeError) as exc:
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
        result["ready_at_tick"] = jni.ready_at
        result["top_screen"] = jni.top_screen
        result["heap"] = host.heap.stats()
        result["guest_ms"] = (host.scheduler.now - host.scheduler.start) // 1_000_000
        result["signature_checks"] = jni.verification_results
        result["assets"] = host.asset_reads
        result["asset_opens"] = sum(size is not None for _, size in host.asset_reads)
        result["threads"] = host.scheduler.states()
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

    def __call__(self, host):
        now = time.monotonic()
        if now < self.next_at:
            return
        self.next_at = now + 10
        self.emit(
            {
                "elapsed_s": int(now - self.start),
                "ticks": host.jni.ticks,
                "thread": host.thread,
                "assets": len(host.asset_reads),
                "swaps": host.angle.info["swaps"] if host.angle else 0,
                "heap_reuses": host.heap.reused,
                "engine_ready": host.jni.ready_at is not None,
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
    parser.add_argument("--native-libc", help="trusted Win64 guest libc accelerator DLL")
    parser.add_argument(
        "--until-ready",
        action="store_true",
        help="run until setRuntimeMsg reports engineIsReady (requires --angle)",
    )
    parser.add_argument("--progress", action="store_true", help="periodic JSON status on stderr")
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
            until_ready=args.until_ready,
            progress=Progress(lambda item: print(json.dumps(item), file=sys.stderr, flush=True))
            if args.progress
            else None,
        )
        print(json.dumps(report, indent=2))
        if "blocked" in report:
            sys.exit(2)
    except (RuntimeError, KeyError, ValueError, OSError, BadZipFile, UcError) as error:
        sys.exit(str(error))
