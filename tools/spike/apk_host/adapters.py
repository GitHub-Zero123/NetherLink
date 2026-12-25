"""Development-only adapter reload. Never re-enter the guest to retry an import."""

import importlib
import sys


class MissingAdapter(RuntimeError):
    """Dispatch ended without handling the call. No guest operation was submitted."""


def reload_adapters():
    from . import angle, file_api, jni, offline, runtime, scheduler

    # Only method changes are safe: no constructor, storage schema, native
    # ABI or initialization changes. The exception class above stays stable.
    for module in (offline, jni, file_api, scheduler, angle, runtime):
        importlib.reload(module)


def bind_adapters(host):
    from . import angle, file_api, jni, offline, runtime, scheduler

    host.__class__ = runtime.Host
    host.jni.__class__ = jni.Jni
    if host.jni.launch:
        host.jni.launch.__class__ = offline.OfflineLaunch
    host.file_api.__class__ = file_api.FileAPI
    for description in host.file_api.fds.values():
        description.__class__ = file_api.Description
    host.scheduler.__class__ = scheduler.Scheduler
    if getattr(host, "angle", None):
        renderer = getattr(host.angle, "renderer", host.angle)
        renderer.__class__ = angle.Angle


def prompt_retry(host, error):
    """Developer prompt, only installed explicitly by the command line."""
    print(f"tick {host.jni.ticks}, thread {host.thread}: {error}", file=sys.stderr)
    while True:
        print("r: reload and retry this call | q: stop", file=sys.stderr, flush=True)
        line = sys.stdin.readline()
        if not line or line.strip() == "q":
            return False
        if line.strip() == "r":
            try:
                reload_adapters()
                bind_adapters(host)
            except (SyntaxError, ImportError) as exc:
                print(exc, file=sys.stderr)
                continue
            return True
