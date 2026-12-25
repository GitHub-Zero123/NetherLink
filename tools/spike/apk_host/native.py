"""Run a synchronous NDK NativeActivity and capture its software window."""

import argparse
import struct
import sys
import zlib
from pathlib import Path
from zipfile import BadZipFile, ZipFile

# Keep direct invocation from the repository root working as well as package imports.
if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    __package__ = "apk_host"

from . import arm64
from .loader import load
from .runtime import Host

WIDTH, HEIGHT = 320, 180


class WindowHost(Host):
    def __init__(self, *, fs=None, assets=None, dynarmic=None):
        super().__init__(fs=fs, assets=assets, dynarmic=dynarmic)
        self.window = self.alloc(8)
        self.buffer = self.alloc(WIDTH * HEIGHT * 4)
        self.locked = False
        self.frame = None

    def dispatch(self, name, a, b, c, d):
        if a == self.window:
            if name == "ANativeWindow_getWidth":
                return WIDTH
            if name == "ANativeWindow_getHeight":
                return HEIGHT
            if name == "ANativeWindow_lock" and not self.locked and not c:
                # ANativeWindow_Buffer: RGBA_8888 with no padding between rows.
                self.uc.mem_write(b, struct.pack("<iiiiQ24x", WIDTH, HEIGHT, WIDTH, 1, self.buffer))
                self.locked = True
                return 0
            if name == "ANativeWindow_unlockAndPost" and self.locked:
                self.frame = self.read(self.buffer, WIDTH * HEIGHT * 4)
                self.locked = False
                return 0
        return super().dispatch(name, a, b, c, d)


def render(apk, library="libsmoke.so", *, fs=None, assets=None, dynarmic=None):
    with ZipFile(apk) as archive:
        host = WindowHost(fs=fs, assets=assets, dynarmic=dynarmic)
        try:
            return render_native(host, archive, library)
        finally:
            if host.native_libc:
                host.native_libc.close()
            host.file_api.close_all()


def render_native(host, apk, library):
    libraries = load(host, apk, library)
    entry = libraries[-1].exports["ANativeActivity_onCreate"]
    callbacks = host.alloc(16 * 8)
    paths = [host.blob(path + b"\0") for path in (b"/data/files", b"/sdcard/files", b"/sdcard/obb")]
    jni = host.jni
    activity = host.blob(
        struct.pack(
            "<6Qi4x3Q",
            callbacks,
            jni.vm,
            jni.env,
            jni.activity,
            paths[0],
            paths[1],
            35,
            0,
            jni.assets,
            paths[2],
        )
    )
    host.call("ANativeActivity_onCreate", entry, activity, 0, 0)
    # Offsets in the NDK's ANativeActivityCallbacks (not the GameActivity ABI).
    for slot, event in [
        (0, "start"),
        (1, "resume"),
        (7, "windowCreated"),
        (10, "windowDestroyed"),
        (3, "pause"),
        (4, "stop"),
        (5, "destroy"),
    ]:
        (fn,) = struct.unpack("<Q", host.read(callbacks + slot * 8, 8))
        if fn:
            host.call(event, fn, activity, host.window if slot in (7, 10) else 0)
    if not host.frame:
        raise RuntimeError("no software window frame posted")
    return host.frame


def png(frame, width=WIDTH, height=HEIGHT):
    if len(frame) != width * height * 4:
        raise ValueError("bad RGBA size")

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    stride = width * 4
    rows = b"".join(b"\0" + frame[i : i + stride] for i in range(0, len(frame), stride))
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", header)
        + chunk(b"IDAT", zlib.compress(rows))
        + chunk(b"IEND", b"")
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("apk")
    parser.add_argument("output", type=Path)
    parser.add_argument("--lib", default="libsmoke.so")
    parser.add_argument("--dynarmic")
    args = parser.parse_args()
    try:
        data = png(render(args.apk, args.lib, dynarmic=args.dynarmic))
        with args.output.open("xb") as file:
            file.write(data)
        print(f"{WIDTH}x{HEIGHT}: {args.output}")
    except (*arm64.errors, KeyError, ValueError, OSError, BadZipFile) as error:
        sys.exit(str(error))
