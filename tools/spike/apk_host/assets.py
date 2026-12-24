"""Android AssetManager source, independent from mutable app volumes."""

import errno
from collections.abc import Iterable
from pathlib import PurePosixPath as Path
from typing import Protocol

from .vfs import FileSystem, Source, guest_path


class AssetProvider(Protocol):
    def lookup(self, path: Path) -> Source | None: ...
    def tree(self, path: Path) -> Iterable[tuple[Path, Source]]: ...


def asset_path(name: str):
    if name.startswith("/") or not Path(name).parts:
        raise OSError(errno.EINVAL, "invalid relative asset path")
    return guest_path(name).relative_to("/")


class ApkAssets:
    def __init__(self, apk):
        self.apk = apk

    def _source(self, entry):
        return Source(entry.file_size, lambda: self.apk.open(entry))

    def lookup(self, path):
        entry = self.apk.NameToInfo.get("assets/" + path.as_posix())
        return self._source(entry) if entry and not entry.is_dir() else None

    def tree(self, path):
        prefix = "assets/" if not path.parts else "assets/" + path.as_posix() + "/"
        for entry in self.apk.infolist():
            if entry.filename.startswith(prefix) and not entry.is_dir():
                yield asset_path(entry.filename[len(prefix) :]), self._source(entry)


def install(fs: FileSystem, provider: AssetProvider, src: str, dest: str, directory: bool):
    source = asset_path(src)
    target = guest_path(dest)
    if not directory:
        item = provider.lookup(source)
        if item is None:
            return 0
        fs.seed(str(target), item)
        return 1
    count = 0
    for relative, item in provider.tree(source):
        # Validate again at the mount boundary, including for custom providers.
        fs.seed(str(target / asset_path(str(relative))), item)
        count += 1
    return count
