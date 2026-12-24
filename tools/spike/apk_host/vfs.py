"""Guest storage contracts. No Android ABI, Unicorn or host filesystem dependencies."""

import errno
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import PurePosixPath as Path
from typing import BinaryIO, Protocol


@dataclass(frozen=True, kw_only=True)
class OpenMode:
    read: bool = True
    write: bool = False
    create: bool = False
    exclusive: bool = False
    truncate: bool = False
    append: bool = False


@dataclass(frozen=True)
class Metadata:
    directory: bool
    size: int = 0
    inode: int = 1
    mtime: int = 0


@dataclass(frozen=True)
class Space:
    capacity: int
    available: int


@dataclass(frozen=True)
class Source:
    """Immutable initial data. The opener is valid for the duration of this APK run."""

    size: int
    open: Callable[[], BinaryIO]


class File(Protocol):
    """One open description. The ABI adapter owns the cursor and enforces access mode."""

    def stat(self) -> Metadata: ...
    def read_at(self, offset: int, count: int) -> bytes: ...
    def write_at(self, offset: int, data: bytes) -> int: ...
    def truncate(self, size: int) -> None: ...
    def flush(self) -> None: ...
    def close(self) -> None: ...


class Volume(Protocol):
    """Business backend. Paths are relative to its mount, '.' is root. Raise OSError on failure."""

    def space(self) -> Space: ...
    def stat(self, path: Path) -> Metadata: ...
    def listdir(self, path: Path) -> list[str]: ...
    def open(self, path: Path, mode: OpenMode) -> File: ...
    def mkdir(self, path: Path) -> None: ...
    def remove(self, path: Path, *, directory: bool) -> None: ...
    def rename(self, src: Path, dst: Path) -> None: ...
    def seed(self, path: Path, source: Source) -> None: ...


def guest_path(value: str) -> Path:
    if not value or "\0" in value or "\\" in value or ":" in value:
        raise OSError(errno.EINVAL, "invalid guest path")
    if ".." in Path(value).parts:
        raise OSError(errno.EACCES, "parent traversal is not allowed")
    return Path("/" + value.lstrip("/"))


@dataclass(frozen=True)
class Mount:
    root: Path
    volume: Volume
    readonly: bool


class FileSystem:
    """Longest component-prefix routing. Unmounted names never fall back to Windows."""

    def __init__(self):
        self.mounts: dict[Path, Mount] = {}

    def mount(self, root: str, volume: Volume, *, readonly: bool = False):
        path = guest_path(root)
        if not root.startswith("/") or path == Path("/") or path in self.mounts:
            raise ValueError(f"invalid or duplicate mount point: {root}")
        # A nested mount makes its parents visible. Materialize the parents
        # in the outer writable volume too, so creating siblings still works.
        for parent in reversed(path.parents):
            if not any(parent.is_relative_to(root) for root in self.mounts):
                continue
            base, key = self._resolve(parent)
            try:
                if not base.volume.stat(key).directory:
                    raise OSError(errno.ENOTDIR, "mount parent is a file")
            except FileNotFoundError:
                if not base.readonly:
                    base.volume.mkdir(key)
        self.mounts[path] = Mount(path, volume, readonly)

    def _resolve(self, path: Path, *, mutating=False):
        for root in (path, *path.parents):
            mount = self.mounts.get(root)
            if mount:
                if mutating and mount.readonly:
                    raise OSError(errno.EROFS, "read-only mount")
                return mount, path.relative_to(root)
        raise OSError(errno.ENOENT, "outside mounted storage")

    def _ancestor(self, path: Path):
        return any(path in root.parents for root in self.mounts)

    def stat(self, value: str) -> Metadata:
        path = guest_path(value)
        if self._ancestor(path):
            return Metadata(True)
        mount, key = self._resolve(path)
        return mount.volume.stat(key)

    def listdir(self, value: str) -> list[str]:
        path = guest_path(value)
        children = {root.parts[len(path.parts)] for root in self.mounts if path in root.parents}
        try:
            mount, key = self._resolve(path)
            children.update(mount.volume.listdir(key))
        except OSError as exc:
            if exc.errno != errno.ENOENT or not children:
                raise
        return sorted(children)

    def space(self, value: str) -> Space:
        path = guest_path(value)
        self.stat(value)
        mount, _ = self._resolve(path)
        space = mount.volume.space()
        return Space(space.capacity, 0) if mount.readonly else space

    def writable(self, value: str) -> bool:
        self.stat(value)
        path = guest_path(value)
        if not any(path.is_relative_to(root) for root in self.mounts):
            return False
        mount, _ = self._resolve(path)
        return not mount.readonly

    def open(self, value: str, mode: OpenMode = OpenMode()) -> File:
        path = guest_path(value)
        if self._ancestor(path):
            raise OSError(errno.EISDIR, "virtual directory")
        if (mode.truncate or mode.append) and not mode.write:
            raise OSError(errno.EINVAL, "write access required")
        mount, key = self._resolve(path, mutating=mode.write or mode.create)
        return mount.volume.open(key, mode)

    def mkdir(self, value: str):
        path = guest_path(value)
        if self._ancestor(path) or path in self.mounts:
            raise OSError(errno.EEXIST, "mount directory")
        mount, key = self._resolve(path, mutating=True)
        mount.volume.mkdir(key)

    def _mutable(self, value: str):
        path = guest_path(value)
        if path in self.mounts or self._ancestor(path):
            raise OSError(errno.EBUSY, "mount boundary")
        return self._resolve(path, mutating=True)

    def remove(self, value: str, *, directory=False):
        mount, key = self._mutable(value)
        mount.volume.remove(key, directory=directory)

    def rename(self, src: str, dst: str):
        origin, old = self._mutable(src)
        target, new = self._mutable(dst)
        if origin is not target:
            raise OSError(errno.EXDEV, "cross-mount rename")
        origin.volume.rename(old, new)

    def seed(self, value: str, source: Source):
        mount, key = self._mutable(value)
        mount.volume.seed(key, source)

    def usage(self):
        result = {}
        for root, mount in self.mounts.items():
            space = mount.volume.space()
            result[str(root)] = {
                "capacity": space.capacity,
                "available": 0 if mount.readonly else space.available,
                "readonly": mount.readonly,
            }
        return result
