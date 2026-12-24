"""Storage contracts, without any SDK, APK or graphics dependency."""

import errno
import struct
import sys
import unittest
from io import BytesIO
from pathlib import Path as HostPath
from pathlib import PurePosixPath as Path

# Keep direct invocation from the repository root working as well as package imports.
if not __package__:
    sys.path.insert(0, str(HostPath(__file__).resolve().parents[1]))
    __package__ = "apk_host"

from .assets import ApkAssets, install
from .memory_volume import MemoryVolume, app_filesystem
from .runtime import Host
from .vfs import FileSystem, OpenMode, Source

RW = OpenMode(write=True, create=True)


class StorageTests(unittest.TestCase):
    def setUp(self):
        self.fs = FileSystem()
        self.fs.mount("/app", MemoryVolume(10))

    def test_nested_mount_and_path_boundaries(self):
        self.fs.mount("/app/games/saves", MemoryVolume(2))
        self.fs.mkdir("/app/games/saves-old")
        self.assertEqual(self.fs.listdir("/app/games"), ["saves", "saves-old"])
        path = "/app/games/saves/one"
        f = self.fs.open(path, RW)
        f.write_at(0, b"12")
        self.assertEqual(self.fs.space(path).available, 0)
        self.assertEqual(self.fs.space("/app/games/saves-old").available, 10)
        for parent in ("/app/games", "/app/games/saves"):
            with self.assertRaises(OSError) as err:
                self.fs.remove(parent, directory=True)
            self.assertEqual(err.exception.errno, errno.EBUSY)
        with self.assertRaises(OSError) as err:
            self.fs.rename(path, "/app/one")
        self.assertEqual(err.exception.errno, errno.EXDEV)
        for bad in ("C:/foo", r"/app/..\test", "/app/../other", "/app/x\0y", "/app2/foo", "../app/bar"):
            with self.assertRaises(OSError):
                self.fs.open(bad, RW)
        f.close()

    def test_rename_unlink_and_open_lifetime(self):
        x = self.fs.open("/app/x", RW)
        x.write_at(0, b"old")
        y = self.fs.open("/app/y", RW)
        y.write_at(0, b"new")
        self.fs.rename("/app/y", "/app/x")
        self.assertEqual(x.read_at(0, 3), b"old")
        self.assertEqual(self.fs.stat("/app/x").inode, y.stat().inode)
        self.fs.remove("/app/x")
        self.assertEqual(self.fs.listdir("/app"), [])
        self.assertEqual(self.fs.space("/app").available, 4)
        x.close()
        y.close()
        y.close()
        self.assertEqual(self.fs.space("/app").available, 10)

    def test_quota_failure_preserves_contents(self):
        f = self.fs.open("/app/file", RW)
        f.write_at(4, b"abcd")
        self.assertEqual(f.read_at(0, 8), bytes(4) + b"abcd")
        with self.assertRaises(OSError) as err:
            f.write_at(7, b"1234")
        self.assertEqual(err.exception.errno, errno.ENOSPC)
        self.assertEqual(f.read_at(7, 4), b"d")
        self.assertEqual(self.fs.space("/app").available, 2)
        f.truncate(2)
        self.assertEqual(self.fs.space("/app").available, 8)
        f.close()

    def test_compressed_script_package_inflates_once_per_seed(self):
        from unittest.mock import patch
        from zipfile import ZIP_DEFLATED, ZipFile

        data = BytesIO()
        with ZipFile(data, "w", ZIP_DEFLATED) as z:
            z.writestr("assets/assets/vanilla.mcp", b"abcdefgh")
        with ZipFile(data) as apk, patch.object(apk, "read", wraps=apk.read) as read:
            install(self.fs, ApkAssets(apk), "assets/vanilla.mcp", "/app/pkg", False)
            read.assert_not_called()
            f = self.fs.open("/app/pkg", RW)
            self.assertEqual(f.read_at(6, 2), b"gh")
            self.assertEqual(f.read_at(0, 2), b"ab")
            f.close()
            other = self.fs.open("/app/pkg", RW)
            self.assertEqual(other.read_at(4, 2), b"ef")
            other.write_at(0, b"A")
            self.assertEqual(other.read_at(0, 4), b"Abcd")
            other.close()
            read.assert_called_once()
            self.assertEqual(apk.read("assets/assets/vanilla.mcp"), b"abcdefgh")

    def test_readonly_and_lazy_asset_seed(self):
        reads = []

        def source():
            reads.append(True)
            return BytesIO(b"original")

        volume = MemoryVolume(4)
        volume.seed(Path("a"), Source(8, source))
        self.fs.mount("/rom", volume, readonly=True)
        self.assertEqual(self.fs.space("/rom/a").available, 0)
        with self.assertRaises(OSError) as err:
            self.fs.open("/rom/a", RW)
        self.assertEqual(err.exception.errno, errno.EROFS)
        with self.assertRaises(OSError):
            self.fs.remove("/rom/a")
        f = self.fs.open("/rom/a")
        with self.assertRaises(OSError):
            f.truncate(0)
        self.assertFalse(reads)
        self.assertEqual(f.read_at(0, 3), b"ori")
        f.close()
        self.fs.seed("/app/seed", Source(8, source))
        reader = self.fs.open("/app/seed")
        writer = self.fs.open("/app/seed", RW)
        self.assertEqual(len(reads), 1)
        writer.write_at(0, b"O")
        self.assertEqual(reader.read_at(0, 8), b"Original")
        self.assertEqual(self.fs.space("/app").available, 2)
        reader.close()
        writer.close()

    def test_custom_asset_provider_shared_by_jni_and_ndk(self):
        class Assets:
            def lookup(self, key):
                return Source(3, lambda: BytesIO(b"mod")) if key == Path("packs/a") else None

            def tree(self, key):
                yield Path("a"), self.lookup(key / "a")

        h = Host(fs=self.fs, assets=Assets())
        ref = h.android("AAssetManager_open", h.jni.assets, h.blob(b"packs/a\0"), 0, 0)
        buf = h.alloc(3)
        self.assertEqual(h.android("AAsset_read", ref, buf, 3, 0), 3)
        self.assertEqual(h.read(buf, 3), b"mod")
        self.assertEqual(install(h.fs, h.assets, "packs", "/app/out", True), 1)
        self.assertEqual(self.fs.listdir("/app/out"), ["a"])
        self.assertEqual(h.android("AAssetManager_open", h.jni.assets, h.blob(b"../a\0"), 0, 0), 0)

    def test_stdio_native_and_java_see_same_volume(self):
        h = Host(fs=self.fs)

        def call(name, *args):
            return h.call(name, h.trap(name), *args)

        def c(text):
            return h.blob(text.encode() + b"\0")

        cls = h.jni.clazz("com/mojang/minecraftpe/MainActivity")
        method = call(
            "jni:33", h.jni.env, cls, c("calculateAvailableDiskFreeSpace"), c("(Ljava/lang/String;)J")
        )
        arg = h.blob(struct.pack("<Q", h.jni.string("/app")))
        va = h.blob(struct.pack("<QQQii", arg, 0, 0, 0, 0))

        def available():
            return call("jni:53", h.jni.env, h.jni.activity, method, va)

        self.assertEqual(available(), 10)
        filename = c("/app/options")
        stream = call("fopen", filename, c("w+e"))
        self.assertNotEqual(stream, 0)
        self.assertEqual(call("fwrite", c("abcdef"), 2, 3, stream), 3)
        self.assertEqual(call("fflush", stream), 0)
        self.assertEqual(available(), 4)
        buf = h.alloc(128)
        self.assertEqual(call("statvfs", filename, buf), 0)
        self.assertEqual(struct.unpack_from("<Q", h.read(buf, 128), 32)[0], 4)
        self.assertEqual(call("fwrite", c("12345"), 1, 5, stream), 0)
        self.assertEqual(call("ferror", stream), 1)
        self.assertEqual(h.read(h.scheduler.current.errno, 4), struct.pack("<i", errno.ENOSPC))
        self.assertEqual(call("clearerr", stream), 0)
        self.assertEqual(call("ferror", stream), 0)
        self.assertEqual(call("fclose", stream), 0)
        fd = call("open", filename, 2, 0)
        self.assertEqual(call("read", fd, buf, 7), 6)
        self.assertEqual(h.read(buf, 6), b"abcdef")
        self.assertEqual(call("ftruncate", fd, 1), 0)
        self.assertEqual(call("close", fd), 0)
        self.assertEqual(available(), 9)
        stream = call("fopen", filename, c("a"))
        call("fseek", stream, 0, 0)
        call("fputs", c("bc"), stream)
        call("fclose", stream)
        self.assertEqual(self.fs.stat("/app/options").size, 3)
        folder = call("opendir", c("/app"))
        entry = call("readdir", folder)
        self.assertEqual(h.text(entry + 19), "options")
        self.assertEqual(call("readdir", folder), 0)
        call("closedir", folder)
        self.assertEqual(call("unlink", filename), 0)
        self.assertEqual(available(), 10)

    def test_getc_pushback_and_seek(self):
        h = Host(fs=self.fs)
        path = "/app/script"
        self.fs.seed(path, Source(2, lambda: BytesIO(b"\xffA")))
        stream = h.file_io("fopen", h.blob(path.encode() + b"\0"), h.blob(b"r\0"), 0, 0)
        buf = h.alloc(2)
        self.assertEqual(h.file_io("getc", stream, 0, 0, 0), 255)
        self.assertEqual(h.file_io("ungetc", 66, stream, 0, 0), 66)
        self.assertEqual(h.file_io("fread", buf, 1, 2, stream), 2)
        self.assertEqual(h.read(buf, 2), b"BA")
        self.assertEqual(h.file_io("getc", stream, 0, 0, 0), -1)
        self.assertEqual(h.file_io("feof", stream, 0, 0, 0), 1)
        self.assertEqual(h.file_io("ungetc", 67, stream, 0, 0), 67)
        self.assertEqual(h.file_io("feof", stream, 0, 0, 0), 0)
        self.assertEqual(h.file_io("fseek", stream, 0, 0, 0), 0)
        self.assertEqual(h.file_io("getc", stream, 0, 0, 0), 255)
        h.file_io("fclose", stream, 0, 0, 0)

    def test_redirect_world_storage_without_modifying_runtime(self):
        paths = []

        class WorldVolume(MemoryVolume):
            def open(self, path, mode):
                paths.append(path)
                return super().open(path, mode)

        fs = app_filesystem()
        fs.mount("/data/files/games/com.netease/minecraftWorlds", WorldVolume(64))
        h = Host(fs=fs)
        dest = h.blob(b"/data/files/games/com.netease/minecraftWorlds/slot\0")
        fd = h.dispatch("open", dest, 0x42, 0, 0)
        self.assertEqual(paths, [Path("slot")])
        self.assertEqual(h.dispatch("write", fd, h.blob(b"abc"), 3, 0), 3)
        h.file_api.close_all()
        self.assertEqual(fs.space("/data/files/games/com.netease/minecraftWorlds").available, 61)


if __name__ == "__main__":
    unittest.main()
