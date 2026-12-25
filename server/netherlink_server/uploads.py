"""Mod files pushed by agents.

This server keeps no projects. An agent has the repository; it sends the files here, they are
synced to the phone and dropped again after some idle hours or when the container stops.
"""

from __future__ import annotations

import asyncio
import re
import secrets
import shutil
import tempfile
import time
import zipfile
from collections.abc import AsyncIterator
from dataclasses import dataclass
from pathlib import Path, PurePosixPath

from .nlk import Refused

IDLE_SECONDS = 6 * 3600
TICKET_SECONDS = 600
MAX_FILES = 20_000
MAX_MODS = 32


@dataclass
class Ticket:
    mod: str
    expires: float


def relative(text: str) -> PurePosixPath:
    parts = text.split("/")
    bad = any(part in ("", ".", "..") or len(part.encode()) > 255 for part in parts)
    if bad or len(text) > 1024 or "\\" in text or not text.isprintable():
        raise Refused(f"文件路径无效：{text[:200]!r}")
    return PurePosixPath(*parts)


class Uploads:
    def __init__(self, root: Path, limit: int):
        self.root = root
        self.limit = limit
        self.lock = asyncio.Lock()  # held while files change or nlk reads them
        self._used: dict[str, float] = {}
        self._tickets: dict[str, Ticket] = {}
        root.mkdir(mode=0o700, parents=True, exist_ok=True)

    def folder(self, mod: str) -> Path:
        if not re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]{0,63}", mod):
            raise Refused("Mod 名称只能包含字母、数字、_、- 和 .，最多 64 个字符")
        return self.root / mod

    def existing(self, mod: str, path: str = "") -> Path:
        target = self.folder(mod)
        if path:
            target = target.joinpath(relative(path.strip("/")))
        if not target.is_dir():
            raise Refused(f"服务器上没有 {mod}/{path}。文件可能已过期，请重新推送。")
        self._used[mod] = time.monotonic()
        return target

    def _size(self, folder: Path) -> tuple[int, int]:
        sizes = [item.stat().st_size for item in folder.rglob("*") if item.is_file()]
        return len(sizes), sum(sizes)

    def _room(self, replacing: Path | None = None) -> int:
        """Bytes still free, after dropping what nobody used for a while."""
        now = time.monotonic()
        for folder in list(self.root.iterdir()):
            if not folder.name.startswith(".") and now - self._used.setdefault(folder.name, now) > IDLE_SECONDS:
                self._drop(folder.name)
        others = [item for item in self.root.iterdir() if item != replacing and not item.name.startswith(".")]
        if len(others) >= MAX_MODS and (replacing is None or not replacing.exists()):
            raise Refused(f"最多保留 {MAX_MODS} 个 Mod，请先删除不用的")
        return self.limit - sum(self._size(item)[1] for item in others)

    def _drop(self, mod: str) -> None:
        shutil.rmtree(self.folder(mod))
        self._used.pop(mod, None)

    # ---- Single files ----

    async def write(self, mod: str, files: dict[str, bytes], delete: list[str]) -> dict[str, int]:
        folder = self.folder(mod)
        targets = {folder.joinpath(relative(path)): content for path, content in files.items()}
        removed = [folder.joinpath(relative(path)) for path in delete]
        async with self.lock:
            room = self._room(folder)
            for path in removed:
                if path.is_dir():
                    shutil.rmtree(path)
                else:
                    path.unlink(missing_ok=True)
            count, size = self._size(folder) if folder.is_dir() else (0, 0)
            if size + sum(map(len, targets.values())) > room or count + len(targets) > MAX_FILES:
                raise Refused("超过服务器的临时空间上限")
            try:
                folder.mkdir(mode=0o700, exist_ok=True)
                for path, content in targets.items():
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_bytes(content)
            except (FileExistsError, NotADirectoryError, IsADirectoryError) as problem:
                raise Refused("同一个路径不能既是文件又是目录") from problem
            self._used[mod] = time.monotonic()
            count, size = self._size(folder)
            return {"files": count, "bytes": size}

    async def remove(self, mod: str) -> None:
        async with self.lock:
            if self.folder(mod).is_dir():
                self._drop(mod)

    async def list(self) -> list[dict[str, object]]:
        async with self.lock:
            self._room()
            result = []
            for folder in sorted(self.root.iterdir()):
                if not folder.name.startswith("."):
                    count, size = self._size(folder)
                    result.append({"mod": folder.name, "files": count, "bytes": size})
            return result

    # ---- Whole folders, as a zip ----

    def ticket(self, mod: str) -> str:
        """A secret that allows one upload, so that the agent's shell never holds the MCP token."""
        self.folder(mod)
        now = time.monotonic()
        self._tickets = {key: ticket for key, ticket in self._tickets.items() if ticket.expires > now}
        if len(self._tickets) >= 100:
            raise Refused("未使用的上传地址太多，请稍后再试")
        key = secrets.token_urlsafe(32)
        self._tickets[key] = Ticket(mod, now + TICKET_SECONDS)
        return key

    async def receive(self, key: str, body: AsyncIterator[bytes]) -> dict[str, object] | None:
        """Replaces a mod with the zip in body; None if the ticket is not valid."""
        ticket = self._tickets.pop(key, None)
        if ticket is None or ticket.expires < time.monotonic():
            return None
        with tempfile.TemporaryDirectory(dir=self.root, prefix=".upload-") as directory:
            archive, size = Path(directory) / "archive", 0
            with archive.open("wb") as out:
                async for chunk in body:
                    size += len(chunk)
                    if size > self.limit // 2:
                        raise Refused(f"压缩包超过 {self.limit // 2 // 1024 // 1024} MB")
                    out.write(chunk)
            unpacked = Path(directory) / "files"
            folder = self.folder(ticket.mod)
            async with self.lock:
                room = self._room(folder)
                await asyncio.to_thread(self._unpack, archive, unpacked, room - size)
                if folder.exists():
                    self._drop(ticket.mod)
                unpacked.rename(folder)
                self._used[ticket.mod] = time.monotonic()
            count, size = self._size(folder)
            return {"mod": ticket.mod, "files": count, "bytes": size}

    @staticmethod
    def _unpack(archive: Path, target: Path, room: int) -> None:
        target.mkdir(mode=0o700)
        try:
            with zipfile.ZipFile(archive) as source:
                entries = [entry for entry in source.infolist() if not entry.is_dir()]
                if len(entries) > MAX_FILES:
                    raise Refused(f"文件超过 {MAX_FILES} 个")
                for entry in entries:
                    path = target.joinpath(relative(entry.filename))
                    path.parent.mkdir(parents=True, exist_ok=True)
                    # Count what comes out; the sizes in the archive are only claims. Links and
                    # permissions in it are ignored: every entry becomes a plain file.
                    with source.open(entry) as data, path.open("xb") as out:
                        while chunk := data.read(1 << 20):
                            room -= len(chunk)
                            if room < 0:
                                raise Refused("解压后超过服务器的临时空间上限")
                            out.write(chunk)
        except (zipfile.BadZipFile, NotImplementedError, RuntimeError, OSError, EOFError) as problem:
            raise Refused(f"无法解压：{problem}") from problem
        except ValueError as problem:
            raise Refused("无法解压：压缩包已损坏") from problem
