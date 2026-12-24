"""Guest-only names for Java's copyInnerAsset* operations, backed by the APK."""

import struct
from pathlib import PurePosixPath


class AssetMounts:
    def __init__(self):
        self.files = {}
        self.dirs = set()
        self.copies = []

    def copy(self, apk, src, dest, directory):
        source = PurePosixPath(src)
        target = PurePosixPath(dest)
        roots = ("/data/files", "/data/cache", "/sdcard/files")
        if (
            source.is_absolute()
            or not source.parts
            or ".." in source.parts
            or ".." in target.parts
            or not any(target.is_relative_to(r) for r in roots)
        ):
            raise ValueError("invalid guest asset path")
        # Do not decompress the whole tree: even one directory is over 400 MB.
        prefix = "assets/" + source.as_posix()
        matches = {}
        if directory:
            prefix += "/"
            for info in apk.infolist():
                if not info.filename.startswith(prefix) or info.is_dir():
                    continue
                relative = PurePosixPath(info.filename[len(prefix) :])
                if relative.is_absolute() or ".." in relative.parts:
                    raise ValueError("invalid APK entry")
                matches[target / relative] = info
        elif prefix in apk.NameToInfo:
            matches[target] = apk.getinfo(prefix)
        for path, info in matches.items():
            self.files[path] = info
            self.dirs.update(path.parents)
        self.copies.append((src, dest, len(matches)))
        return bool(matches)

    def stat(self, path):
        info = self.files.get(path)
        directory = path in self.dirs
        if not info and not directory:
            return None
        # Linux arm64 struct stat: st_mode @16, st_size @48, st_blksize @56.
        buf = bytearray(128)
        struct.pack_into("<II", buf, 16, 0o40555 if directory else 0o100444, 1)
        struct.pack_into("<qi", buf, 48, 4096 if directory else info.file_size, 4096)
        return bytes(buf)
