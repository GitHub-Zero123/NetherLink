"""Bionic arm64 file ABI. This is the only layer that knows about guest fds and FILE*."""

import errno
import struct
from dataclasses import dataclass

from .vfs import File, Metadata, OpenMode, guest_path

IMPORTS = {
    "open",
    "__open_2",
    "close",
    "read",
    "__read_chk",
    "write",
    "lseek",
    "ftruncate",
    "fsync",
    "access",
    "stat",
    "fstat",
    "mkdir",
    "unlink",
    "rmdir",
    "remove",
    "rename",
    "readlink",
    "statvfs",
    "fopen",
    "fclose",
    "fflush",
    "fread",
    "fwrite",
    "fseek",
    "fseeko",
    "ftell",
    "ftello",
    "fileno",
    "rewind",
    "feof",
    "ferror",
    "clearerr",
    "fgets",
    "getc",
    "ungetc",
    "fputs",
    "fputc",
    "opendir",
    "readdir",
    "closedir",
    "rewinddir",
}
LIMIT = 16 << 20


def flags_mode(flags):
    if flags & 3 == 3:
        raise OSError(errno.EINVAL, "invalid access mode")
    return OpenMode(
        read=flags & 3 != 1,
        write=flags & 3 != 0,
        create=bool(flags & 0x40),
        exclusive=bool(flags & 0x80),
        truncate=bool(flags & 0x200),
        append=bool(flags & 0x400),
    )


def stream_mode(mode):
    if not mode or mode[0] not in "rwa" or any(ch not in "+bex" for ch in mode[1:]):
        raise OSError(errno.EINVAL, "invalid fopen mode")
    first = mode[0]
    return OpenMode(
        read=first == "r" or "+" in mode,
        write=first != "r" or "+" in mode,
        create=first != "r",
        exclusive="x" in mode,
        truncate=first == "w",
        append=first == "a",
    )


def signed(n):
    return n - (1 << 64) if n >> 63 else n


def urandom_stat():
    # bionic arm64 struct stat: st_mode at 16, st_rdev at 32.
    # Device 1:9; keep the virtual devfs distinct from guest app storage.
    return struct.pack("<QQII8xQ16xi68x", 2, 9, 0o020666, 1, 0x109, 4096)


def stat_bytes(meta: Metadata, writable: bool):
    # Linux arm64 struct stat: st_mode @16, st_size @48, st_blksize @56.
    mode = (0o40555 if meta.directory else 0o100444) | (0o200 if writable else 0)
    size = 4096 if meta.directory else meta.size
    return struct.pack(
        "<QQII24xqi4xq6q8x",
        1,
        meta.inode,
        mode,
        1,
        size,
        4096,
        (size + 511) // 512,
        meta.mtime,
        0,
        meta.mtime,
        0,
        meta.mtime,
        0,
    )


@dataclass
class Description:
    writable: bool
    mode: OpenMode
    file: File
    offset: int = 0
    eof: bool = False
    error: bool = False
    pushed: bytes = b""

    def seek(self, offset, whence):
        if whence not in (0, 1, 2):
            raise OSError(errno.EINVAL, "bad seek mode")
        pos = (0, self.offset, self.file.stat().size)[whence] + signed(offset)
        if not 0 <= pos < 1 << 63:
            raise OSError(errno.EINVAL, "bad seek position")
        self.offset = pos
        self.pushed = b""
        self.eof = False
        return pos

    def read(self, size):
        if not self.mode.read:
            raise OSError(errno.EBADF, "not readable")
        prefix = self.pushed if size else b""
        rest = min(size, LIMIT) - len(prefix)
        data = prefix + (self.file.read_at(self.offset + len(prefix), rest) if rest else b"")
        if prefix:
            self.pushed = b""
        self.offset += len(data)
        self.eof |= len(data) < size and self.offset >= self.file.stat().size
        return data

    def write(self, data):
        if not self.mode.write:
            raise OSError(errno.EBADF, "not writable")
        offset = self.file.stat().size if self.mode.append else self.offset
        n = self.file.write_at(offset, data)
        self.pushed = b""
        self.offset = offset + n
        return n


class FileAPI:
    def __init__(self, host):
        self.host = host
        self.fds: dict[int, Description] = {}
        self.streams = {}
        self.directories = {}
        self.bytes_written = 0

    def close_all(self):
        # Also release custom handles if a probe stops at an unsupported import.
        errors = []
        while self.fds:
            try:
                self.fds.popitem()[1].file.close()
            except OSError as e:
                errors.append(e)
        self.streams.clear()
        self.directories.clear()
        if errors:
            raise errors[0]

    def open(self, path, mode):
        if len(self.fds) >= 4096:
            raise OSError(errno.EMFILE, "guest fd limit")
        fd = next(i for i in range(100, 4196) if i not in self.fds)
        file = self.host.fs.open(path, mode)
        self.fds[fd] = Description(self.host.fs.writable(path), mode, file)
        return fd

    def fd(self, number):
        if number not in self.fds:
            raise OSError(errno.EBADF, "bad guest fd")
        return self.fds[number]

    def dispatch(self, name, a, b, c, d):
        try:
            return self._call(name, a, b, c, d)
        except OSError as exc:
            # MSVCRT and Linux disagree on ENOTEMPTY.
            code = 39 if exc.errno == errno.ENOTEMPTY else exc.errno or errno.EIO
            self.host.uc.mem_write(self.host.scheduler.current.errno, struct.pack("<i", code))
            stream = {"fread": d, "fwrite": d, "fgets": c, "fputs": b, "fputc": b}.get(name, a)
            if stream in self.streams:
                self.fd(self.streams[stream]).error = True
            if name in ("fopen", "opendir", "readdir", "fgets", "fread", "fwrite"):
                return 0
            return -1

    def _call(self, name, a, b, c, d):
        h = self.host
        fs = h.fs
        write = h.uc.mem_write
        if name in ("open", "__open_2", "fopen"):
            path = h.text(a)
            mode = stream_mode(h.text(b)) if name == "fopen" else flags_mode(b)
            fd = self.open(path, mode)
            if name != "fopen":
                return fd
            stream = h.alloc(160)
            self.streams[stream] = fd
            return stream
        if name == "stat":
            path = h.text(a)
            meta = fs.stat(path)
            write(b, stat_bytes(meta, fs.writable(path)))
            return 0
        if name == "statvfs":
            path = h.text(a)
            space = fs.space(path)
            # One-byte allocation unit matches the default byte-counting volumes.
            write(
                b,
                struct.pack(
                    "<11Q24x",
                    1,
                    1,
                    space.capacity,
                    space.available,
                    space.available,
                    0,
                    0,
                    0,
                    0,
                    int(not fs.writable(path)),
                    255,
                ),
            )
            return 0
        if name == "access":
            path = h.text(a)
            meta = fs.stat(path)
            if (b & 2 and not fs.writable(path)) or (b & 1 and not meta.directory):
                raise OSError(errno.EACCES, "access denied")
            return 0
        if name == "readlink":
            fs.stat(h.text(a))
            raise OSError(errno.EINVAL, "not a link")
        if name == "mkdir":
            fs.mkdir(h.text(a))
            return 0
        if name in ("unlink", "remove", "rmdir"):
            path = h.text(a)
            fs.remove(path, directory=name == "rmdir" or (name == "remove" and fs.stat(path).directory))
            return 0
        if name == "rename":
            fs.rename(h.text(a), h.text(b))
            return 0
        if name == "opendir":
            path = guest_path(h.text(a))
            entries = fs.listdir(str(path))
            ref = h.alloc(280)
            self.directories[ref] = (path, entries, 0)
            return ref
        if name in ("readdir", "rewinddir", "closedir"):
            if a not in self.directories:
                raise OSError(errno.EBADF, "bad DIR")
            path, entries, index = self.directories[a]
            if name == "closedir":
                del self.directories[a]
                return 0
            if name == "rewinddir":
                self.directories[a] = (path, entries, 0)
                return 0
            if index >= len(entries):
                return 0
            entry = entries[index]
            meta = fs.stat(str(path / entry))
            self.directories[a] = (path, entries, index + 1)
            raw = entry.encode()
            if len(raw) > 255:
                raise OSError(errno.ENAMETOOLONG, "dirent too long")
            write(
                a,
                struct.pack("<QqHB256s5x", meta.inode, index + 1, 280, 4 if meta.directory else 8, raw),
            )
            return a
        if name in ("fread", "fwrite"):
            if not b or not c:
                return 0
            file = self.fd(self.streams.get(d))
            size = b * c
            if size > LIMIT:
                raise OSError(errno.EINVAL, "oversized guest stdio transfer")
            if name == "fread":
                data = file.read(size)
                if data:
                    write(a, data)
                return len(data) // b
            return self._write(file, h.read(a, size)) // b
        if name == "getc":
            data = self.fd(self.streams.get(a)).read(1)
            return data[0] if data else -1
        if name == "ungetc":
            file = self.fd(self.streams.get(b))
            # One byte of pushback, without changing the underlying volume.
            if a & 0xFFFFFFFF == 0xFFFFFFFF or file.pushed or not file.mode.read or not file.offset:
                return -1
            file.offset -= 1
            file.pushed = bytes([a & 255])
            file.eof = False
            return a & 255
        if name == "fgets":
            file = self.fd(self.streams.get(c))
            if not 0 < b <= LIMIT:
                return 0
            start = file.offset
            data = file.read(b - 1)
            if not data and b != 1:
                return 0
            if b"\n" in data:
                data = data[: data.index(b"\n") + 1]
                file.offset = start + len(data)
                file.eof = False
            write(a, data + b"\0")
            return a
        if name in ("fputs", "fputc"):
            file = self.fd(self.streams.get(b))
            data = h.cstr(a) if name == "fputs" else bytes([a & 255])
            self._write(file, data)
            return 0 if name == "fputs" else a & 255
        if name == "fflush" and not a:
            for number in self.streams.values():
                self.fd(number).file.flush()
            return 0
        if name in (
            "fclose",
            "fflush",
            "fileno",
            "feof",
            "ferror",
            "clearerr",
            "ftell",
            "ftello",
            "rewind",
            "fseek",
            "fseeko",
        ):
            a = self.streams.get(a)
        file = self.fd(a)
        if name == "fileno":
            return a
        if name == "clearerr":
            file.eof = file.error = False
            return 0
        if name == "feof":
            return int(file.eof)
        if name == "ferror":
            return int(file.error)
        if name in ("ftell", "ftello"):
            return file.offset
        if name == "rewind":
            file.seek(0, 0)
            file.error = False
            return 0
        if name in ("fseek", "fseeko", "lseek"):
            pos = file.seek(b, c)
            return pos if name == "lseek" else 0
        if name == "fstat":
            write(b, stat_bytes(file.file.stat(), file.writable))
            return 0
        if name == "ftruncate":
            if not file.mode.write:
                raise OSError(errno.EBADF, "not writable")
            file.file.truncate(signed(b))
            return 0
        if name in ("read", "__read_chk"):
            if name == "__read_chk" and c > d:
                raise RuntimeError("read exceeds buffer")
            data = file.read(c)
            if data:
                write(b, data)
            return len(data)
        if name == "write":
            return self._write(file, h.read(b, min(c, LIMIT)))
        if name in ("fsync", "fflush"):
            file.file.flush()
            return 0
        if name in ("close", "fclose"):
            del self.fds[a]
            self.streams = {k: v for k, v in self.streams.items() if v != a}
            file.file.close()
            return 0
        raise RuntimeError(f"unsupported file import {name}")

    def _write(self, file, data):
        n = file.write(data)
        self.bytes_written += n
        return n
