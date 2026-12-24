"""Per-run app storage: lazy APK seeds, file-level copy-on-write and a byte quota."""

import errno
import time
from dataclasses import dataclass, field
from pathlib import PurePosixPath as Path

from .vfs import FileSystem, Metadata, OpenMode, Source, Space


@dataclass
class _Node:
    inode: int
    directory: bool = False
    source: Source | None = None
    data: bytearray = field(default_factory=bytearray)
    mtime: int = field(default_factory=lambda: int(time.time()))
    opened: int = 0
    linked: bool = True

    def stat(self):
        size = self.source.size if self.source else len(self.data)
        return Metadata(self.directory, size, self.inode, self.mtime)


class MemoryVolume:
    def __init__(self, capacity: int = 128 << 20):
        if capacity < 0:
            raise ValueError("negative volume size")
        self.capacity = capacity
        self.used = 0
        self._next = 1
        self._nodes = {Path("."): _Node(1, directory=True)}

    def space(self):
        return Space(self.capacity, self.capacity - self.used)

    def _lookup(self, path):
        if path not in self._nodes:
            raise OSError(errno.ENOENT, "missing guest path")
        return self._nodes[path]

    def _directory(self, path):
        if not self._lookup(path).directory:
            raise OSError(errno.ENOTDIR, "not a directory")

    def _add(self, path, *, directory=False, source=None):
        if path in self._nodes:
            raise OSError(errno.EEXIST, "path exists")
        self._directory(path.parent)
        self._next += 1
        node = _Node(self._next, directory, source)
        self._nodes[path] = node
        return node

    def stat(self, path: Path):
        return self._lookup(path).stat()

    def listdir(self, path: Path):
        self._directory(path)
        return [p.name for p in self._nodes if p != path and p.parent == path]

    def mkdir(self, path: Path):
        self._add(path, directory=True)

    def seed(self, path: Path, source: Source):
        for parent in reversed(path.parents):
            if parent not in self._nodes:
                self.mkdir(parent)
        if path not in self._nodes:
            self._add(path, source=source)
        elif self._nodes[path].directory:
            raise OSError(errno.EISDIR, "seed collides with directory")
        # Repeated Java extraction must not overwrite the app's changes.

    def open(self, path: Path, mode: OpenMode):
        if mode.create and path not in self._nodes:
            node = self._add(path)
        elif mode.create and mode.exclusive:
            raise OSError(errno.EEXIST, "exclusive creation")
        else:
            node = self._lookup(path)
        if node.directory:
            raise OSError(errno.EISDIR, "cannot open directory as file")
        handle = _MemoryFile(self, node, mode)
        if mode.truncate:
            handle.truncate(0)
        return handle

    def remove(self, path: Path, *, directory: bool):
        node = self._lookup(path)
        if directory != node.directory:
            raise OSError(errno.ENOTDIR if directory else errno.EISDIR, "wrong file type")
        if directory and self.listdir(path):
            raise OSError(errno.ENOTEMPTY, "directory not empty")
        if path == Path("."):
            raise OSError(errno.EBUSY, "cannot delete root")
        del self._nodes[path]
        node.linked = False
        if not node.opened:
            self.used -= len(node.data)

    def rename(self, src: Path, dst: Path):
        node = self._lookup(src)
        if src == dst:
            return
        self._directory(dst.parent)
        if src in dst.parents or dst == Path("."):
            raise OSError(errno.EINVAL, "invalid move")
        if dst in self._nodes:
            self.remove(dst, directory=node.directory)
        keys = [p for p in self._nodes if p.is_relative_to(src)] if node.directory else [src]
        for key in keys:
            self._nodes[dst / key.relative_to(src)] = self._nodes.pop(key)


class _MemoryFile:
    def __init__(self, volume, node, mode):
        self.mode = mode
        self.volume = volume
        self.node = node
        self.reader = None
        self.closed = False
        node.opened += 1

    def stat(self):
        if self.closed:
            raise OSError(errno.EBADF, "closed file")
        return self.node.stat()

    def read_at(self, offset: int, count: int):
        if not self.mode.read:
            raise OSError(errno.EBADF, "not readable")
        return self._read(offset, count)

    def _read(self, offset, count):
        size = self.stat().size
        if offset < 0 or count < 0:
            raise OSError(errno.EINVAL, "negative offset or count")
        if offset >= size or not count:
            return b""
        if self.node.source:
            if not self.reader:
                self.reader = self.node.source.open()
            self.reader.seek(offset)
            return self.reader.read(count)
        return bytes(self.node.data[offset : offset + count])

    def _resize(self, size):
        if not self.mode.write:
            raise OSError(errno.EBADF, "not writable")
        old = self.stat().size
        if size < 0:
            raise OSError(errno.EINVAL, "negative size")
        delta = size - len(self.node.data)
        if self.volume.used + delta > self.volume.capacity:
            raise OSError(errno.ENOSPC, "volume quota exceeded")
        if self.node.source:
            data = self._read(0, min(old, size))
            if len(data) != min(old, size):
                raise OSError(errno.EIO, "short asset read")
            self.node.data = bytearray(data)
            self.node.source = None
        del self.node.data[size:]
        if len(self.node.data) < size:
            self.node.data.extend(bytes(size - len(self.node.data)))
        self.volume.used += delta
        self.node.mtime = int(time.time())

    def write_at(self, offset: int, data: bytes):
        if offset < 0:
            raise OSError(errno.EINVAL, "negative offset")
        if not data:
            return 0
        self._resize(max(self.stat().size, offset + len(data)))
        self.node.data[offset : offset + len(data)] = data
        return len(data)

    def truncate(self, size: int):
        self._resize(size)

    def flush(self):
        pass  # Writes are immediately visible across all guest handles.

    def close(self):
        if self.closed:
            return
        self.closed = True
        if self.reader:
            self.reader.close()
        self.node.opened -= 1
        if not self.node.linked and not self.node.opened:
            self.volume.used -= len(self.node.data)


def app_filesystem() -> FileSystem:
    fs = FileSystem()
    fs.mount("/data/files", MemoryVolume(512 << 20))
    fs.mount("/data/cache", MemoryVolume(128 << 20))
    fs.mount("/sdcard/files", MemoryVolume(512 << 20))
    fs.mount("/sdcard/obb", MemoryVolume(0), readonly=True)
    return fs
