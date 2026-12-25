"""Keep a trusted APK open and rerun short test windows from a parked checkpoint."""

import argparse
import hashlib
import json
import sys
import time
from contextlib import ExitStack
from pathlib import Path
from zipfile import ZipFile

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    __package__ = "apk_host"

from . import arm64, offline, runtime
from .adapters import bind_adapters, prompt_retry, reload_adapters
from .checkpoint import Checkpoint, RecordedAngle
from .run import MAX_TICKS, TRACY, Progress, _bootstrap, advance


def emit(event):
    print(json.dumps(event), flush=True)


def summary(host):
    return {
        "ticks": host.jni.ticks,
        "swaps": host.angle.info["swaps"],
        "draws": host.angle.info.get("draws", 0),
        "assets": len(host.asset_reads),
        "frame_sha256": hashlib.sha256(host.angle.frame).hexdigest() if host.angle.frame else None,
    }


def trial(snapshot, count, *, reload=False, probe=False, world=False, hud=False):
    start = time.perf_counter()
    host = snapshot.host
    snapshot.restore()
    if reload:
        reload_adapters()
    bind_adapters(host)
    world = world or hud
    probe = probe or world
    if probe:
        if not host.rpc_entry:
            raise RuntimeError("guest has no nativeJsCall entry")
        offline.OfflineLaunch.check_assets(host.fs)
        host.jni.launch = offline.OfflineLaunch(host.rpc_entry, world=world)
        if hud:
            host.jni.launch.enable_hud()
    restored = time.perf_counter()
    target = host.jni.ticks + count
    report = {}
    try:
        for _ in range(count + 256):
            advance(host)
            if host.jni.ticks >= target or (probe and host.jni.launch.done):
                break
        else:
            raise RuntimeError("trial exhausted poll budget")
    except (*arm64.errors, KeyError, ValueError, TypeError) as exc:
        report["blocked"] = str(exc)
    report.update(summary(host))
    if probe:
        report["offline"] = host.jni.launch.report(host.fs)
    report["restore_s"] = round(restored - start, 4)
    report["total_s"] = round(time.perf_counter() - start, 4)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("apk")
    parser.add_argument("--angle", required=True)
    parser.add_argument("--native-libc")
    parser.add_argument("--dynarmic")
    parser.add_argument("--jit-cache")
    parser.add_argument("--fast", action="store_true")
    parser.add_argument(
        "--retry-imports", action="store_true", help="pause on missing adapters for interactive reload"
    )
    parser.add_argument("--at", type=int, default=25, help="checkpoint after this many ticks")
    parser.add_argument("--steps", type=int, default=7, help="number of ticks in each trial")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--probe", action="store_true", help="attempt guest Python RPC after readiness")
    mode.add_argument(
        "--world", action="store_true", help="launch an isolated world after the checkpoint"
    )
    mode.add_argument("--hud", action="store_true", help="wait for a rendered gameplay UI after entry")
    parser.add_argument("--repeat", type=int, help="non-interactive number of trials")
    args = parser.parse_args()
    if not 1 <= args.at <= MAX_TICKS or not 1 <= args.steps <= MAX_TICKS:
        parser.error(f"--at and --steps must be in 1..{MAX_TICKS}")
    if args.dynarmic and (args.fast or args.native_libc):
        parser.error("--dynarmic replaces --native-libc and --fast")
    if args.jit_cache and not args.dynarmic:
        parser.error("--jit-cache requires --dynarmic")
    if args.fast and not args.native_libc:
        parser.error("--fast requires --native-libc")
    if args.repeat is not None and args.repeat < 1:
        parser.error("--repeat must be positive")
    start = time.perf_counter()
    with ExitStack() as stack:
        apk = stack.enter_context(ZipFile(args.apk))
        graphics = RecordedAngle(args.angle)
        stack.callback(graphics.close)
        host = runtime.Host(
            TRACY, native_libc=args.native_libc, dynarmic=args.dynarmic, jit_cache=args.jit_cache
        )
        stack.callback(host.file_api.close_all)
        if host.native_libc:
            stack.callback(host.native_libc.close)
        if args.fast:
            host.native_libc.enable_block_budget()
        if args.retry_imports:
            host.on_missing = prompt_retry
        host.until_ready = True
        host.scheduler.progress = Progress(
            lambda event: print(json.dumps(event), file=sys.stderr, flush=True)
        )
        initial = _bootstrap(host, apk, "engine", True, True, graphics, args.at)
        if initial.get("paused") != "tick target reached":
            emit({"blocked": initial.get("blocked", "checkpoint not reached"), **summary(host)})
            return 2
        host.scheduler.progress = None
        snapshot = Checkpoint(host)
        emit({"checkpoint_s": round(time.perf_counter() - start, 4), **summary(host)})
        mode_args = {"probe": args.probe, "world": args.world, "hud": args.hud}
        if args.repeat:
            failed = False
            for _ in range(args.repeat):
                report = trial(snapshot, args.steps, **mode_args)
                emit(report)
                failed |= (
                    "blocked" in report
                    or (args.probe and not report["offline"]["probe"])
                    or (args.world and not report["offline"]["in_world"])
                    or (args.hud and report["offline"]["hud"]["frame"] is None)
                )
            return 2 if failed else 0
        print("Enter: run | r: reload adapters and run | q: quit", file=sys.stderr, flush=True)
        for line in sys.stdin:
            cmd = line.strip()
            if cmd == "q":
                return 0
            if cmd not in ("", "r"):
                print("Expected Enter, r or q", file=sys.stderr, flush=True)
                continue
            try:
                emit(trial(snapshot, args.steps, reload=cmd == "r", **mode_args))
            except (SyntaxError, ImportError) as exc:
                emit({"reload_error": str(exc)})
            except (*arm64.errors, KeyError, ValueError, TypeError) as exc:
                emit({"restore_error": str(exc)})
    return 0


if __name__ == "__main__":
    sys.exit(main())
