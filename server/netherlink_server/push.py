"""Streams mods from an agent to the phone. This server keeps no copy.

The agent sends the same tar twice. The first pass hashes every file, drops the content and compares
the hashes with the phone's: that is the preview. The second pass hands changed files to the daemon
in small batches, which exist in memory only until the phone has them. Reading from the agent waits
for the phone, so a slow link never piles up data here. The phone's side is the one `nlk sync` uses.
"""

from __future__ import annotations

import asyncio
import contextlib
import hashlib
import json
import logging
import re
import secrets
import tarfile
import tempfile
import time
import zlib
from collections.abc import AsyncIterator, Callable, Coroutine, Iterator
from dataclasses import dataclass, field
from pathlib import Path
from typing import IO, Any

from .nlk import Nlk, Refused

log = logging.getLogger("netherlink.push")

TICKET_SECONDS = 600
STALL_SECONDS = 60
MAX_FILES = 20_000
MAX_TOTAL = 2 * 1024**3
MAX_MANIFEST = 1024 * 1024
BATCH_BYTES = 8 * 1024 * 1024
BATCH_FILES = 500
SHOWN_PATHS = 100
PAGE_BYTES = 512 * 1024
KINDS = {"behavior": "behavior_packs", "resource": "resource_packs"}
AGAIN = "推送中断，手机上可能只更新了一部分文件。请重新获取地址再推送一次，已传完的文件不会重传。"


@dataclass(frozen=True)
class File:
    size: int
    mark: str  # FNV-1a 64, how nlk and the phone compare files
    digest: bytes  # what the second pass has to match


@dataclass
class Pack:
    type: str
    name: str
    source: str
    files: dict[str, File] = field(default_factory=dict)  # by path inside the pack


@dataclass
class Ticket:
    world: str
    paths: list[str]
    reload: str
    expires: float
    packs: list[Pack] | None = None  # set for the second pass
    plan: dict[str, Any] | None = None


def relative(text: str) -> str:
    parts = text.split("/")
    bad = any(part in ("", ".", "..") or len(part.encode()) > 255 for part in parts)
    if bad or len(text) > 1024 or "\\" in text or not text.isprintable():
        raise Refused(f"文件路径无效：{text[:200]!r}")
    return text


def skipped(path: str) -> bool:
    """What nlk sync leaves out as well."""
    *folders, name = path.split("/")
    return any(part.startswith(".") for part in (*folders, name)) or "__pycache__" in folders or name.endswith((".pyc", ".pyo"))


def mark(content: bytes, state: int = 0xCBF29CE484222325) -> int:
    for byte in content:
        state = ((state ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return state


def read_manifest(content: bytes, path: str) -> tuple[str, str]:
    """Pack type and name. NetEase manifests sometimes have comments."""
    try:
        plain = re.sub(
            r'("(?:\\.|[^"\\])*")|//[^\n]*|/\*.*?\*/', lambda m: m[1] or " ", content.decode("utf-8-sig"), flags=re.DOTALL
        )
        document = json.loads(plain)
        modules, uuid = document["modules"], document["header"]["uuid"]
        if not isinstance(modules, list) or not re.fullmatch(r"[0-9a-fA-F]{8}(-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}", uuid):
            raise ValueError
    except (ValueError, KeyError, TypeError, RecursionError):
        raise Refused(f"{path} 不是有效的包 manifest（需要 modules 和 header.uuid）") from None
    resources = any(isinstance(module, dict) and module.get("type") == "resources" for module in modules)
    return "resource" if resources else "behavior", uuid.replace("-", "").lower()


def find_packs(files: dict[str, File], manifests: dict[str, bytes], paths: list[str]) -> list[Pack]:
    """In each of paths: the pack there, or else the packs in its subdirectories. Like nlk sync."""
    roots: dict[str, None] = {}
    for path in paths or [""]:
        base = path.strip("/")
        if base in ("", "."):
            base = ""
        else:
            relative(base)
        prefix = base + "/" if base else ""
        if prefix + "manifest.json" in manifests:
            found = [base]
        else:
            folders = (name.rpartition("/")[0] for name in manifests if name.startswith(prefix))
            found = sorted(folder for folder in folders if "/" not in folder[len(prefix) :])
        if not found:
            where = "、".join(sorted(manifests)[:10]) or "没有任何 manifest.json"
            raise Refused(f"在 {base or '根目录'} 里没有找到包。上传的内容里有：{where}。用 paths 指定包所在的目录。")
        roots |= dict.fromkeys(found)
    packs: dict[tuple[str, str], Pack] = {}
    for root in roots:
        prefix = root + "/" if root else ""
        pack = Pack(*read_manifest(manifests[prefix + "manifest.json"], prefix + "manifest.json"), root)
        if other := packs.get((pack.type, pack.name)):
            raise Refused(f"两个包的 uuid 相同：{other.source or '.'} 和 {root or '.'}")
        pack.files = {path[len(prefix) :]: file for path, file in files.items() if path.startswith(prefix)}
        packs[pack.type, pack.name] = pack
    return list(packs.values())


def module_name(path: str) -> str:
    return path.removesuffix(".py").removesuffix("/__init__").replace("/", ".") if path.endswith(".py") else ""


def reload_for(changed: list[tuple[str, str]], structural: bool) -> tuple[str, list[str]]:
    """How to load these changes, given as (pack type, path), and the Python modules among them."""
    if not changed and not structural:
        return "none", []
    modules = [module_name(path) if kind == "behavior" and path != "__init__.py" else "" for kind, path in changed]
    return ("addons", []) if structural or not all(modules) else ("python", modules)


def make_plan(packs: list[Pack], remote: dict[str, Any]) -> dict[str, Any]:
    """What a push changes on the phone, in the form nlk sync reports it."""
    there = {(pack["type"], pack["name"]): pack for pack in remote["packs"]}
    rows, changed, size, structural = [], [], 0, False
    for pack in packs:
        device = there.get((pack.type, pack.name), {})
        old = {file["path"]: (file["size"], file["hash"]) for file in device.get("files", [])}
        upload = sorted(path for path, file in pack.files.items() if old.get(path) != (file.size, file.mark))
        remove = sorted(old.keys() - pack.files.keys())
        added = not device.get("exists", False)
        rows.append({"type": pack.type, "name": pack.name, "source": pack.source, "added": added, "upload": upload, "remove": remove})
        changed += [(pack.type, path) for path in upload]
        size += sum(pack.files[path].size for path in upload)
        structural |= added or bool(remove)
    now = {(kind, name) for kind, key in KINDS.items() for name in remote.get("active", {}).get(key, [])}
    wanted = {(pack.type, pack.name) for pack in packs}
    reload, modules = reload_for(changed, structural or now != wanted)
    return {
        "packs": rows,
        "removed_packs": [{"type": kind, "name": name} for kind, name in sorted(now - wanted)],
        "upload_files": len(changed),
        "upload_bytes": size,
        "remove_files": sum(len(row["remove"]) for row in rows),
        "reload": reload,
        "python_modules": modules,
    }


def shown(plan: dict[str, Any]) -> dict[str, Any]:
    """The plan without endless lists; the totals stay."""

    def short(paths: list[str]) -> list[str]:
        more = len(paths) - SHOWN_PATHS
        return paths if more <= 0 else [*paths[:SHOWN_PATHS], f"… {more} more"]

    packs = [row | {"upload": short(row["upload"]), "remove": short(row["remove"])} for row in plan["packs"]]
    return plan | {"packs": packs, "python_modules": short(plan["python_modules"])}


class Incoming:
    """The request body as a file, for a worker thread."""

    def __init__(self, body: AsyncIterator[bytes], loop: asyncio.AbstractEventLoop):
        self._body, self._loop, self._rest = aiter(body), loop, b""

    def wait(self, work: Coroutine[Any, Any, Any]) -> Any:
        return asyncio.run_coroutine_threadsafe(work, self._loop).result()

    async def _next(self) -> bytes:
        """The next chunk that is not empty; b"" at the end."""
        try:
            async with asyncio.timeout(STALL_SECONDS):
                async for chunk in self._body:
                    if chunk:
                        return chunk
        except TimeoutError:
            raise Refused(f"{STALL_SECONDS} 秒没有收到数据。") from None
        return b""

    def read(self, size: int) -> bytes:
        self._rest = self._rest or self.wait(self._next())
        part, self._rest = self._rest[:size], self._rest[size:]
        return part


@contextlib.contextmanager
def reading() -> Iterator[None]:
    try:
        yield
    except (tarfile.TarError, EOFError, OSError, zlib.error) as problem:
        raise Refused(f"收到的不是完整的 tar 或 tar.gz：{problem}。") from problem


class Content:
    def __init__(self, data: IO[bytes]):
        self._data = data

    def read(self, size: int = -1) -> bytes:
        with reading():
            return self._data.read(size)


def entries(source: Incoming, limit: int) -> Iterator[tuple[str, int, Content]]:
    """The plain files of a tar stream, compressed or not, without those nlk leaves out."""
    seen: set[str] = set()
    total = 0
    with reading():
        with tarfile.open(fileobj=source, mode="r|*") as archive:  # type: ignore[call-overload]
            for entry in archive:
                name = entry.name.removeprefix("./")
                if entry.isdir() or skipped(relative(name)):
                    continue
                if not entry.isreg():
                    raise Refused(f"不支持链接和特殊文件：{name}（打包时加 --dereference 或排除它）")
                if name in seen:
                    raise Refused(f"文件重复：{name}")
                seen.add(name)
                total += entry.size
                if entry.size > limit:
                    raise Refused(f"{name} 超过单个文件上限 {limit // 1024 // 1024} MB")
                if len(seen) > MAX_FILES or total > MAX_TOTAL:
                    raise Refused(f"内容太多，最多 {MAX_FILES} 个文件、{MAX_TOTAL // 1024**3} GB")
                data = archive.extractfile(entry)
                assert data is not None
                yield name, entry.size, Content(data)


class Pusher:
    def __init__(self, nlk: Nlk, file_limit: int):
        self.nlk = nlk
        self.limit = file_limit
        self._tickets: dict[str, Ticket] = {}

    # ---- Addresses ----

    def _issue(self, ticket: Ticket) -> str:
        now = time.monotonic()
        self._tickets = {key: old for key, old in self._tickets.items() if old.expires > now}
        if len(self._tickets) >= 32:
            raise Refused("未使用的推送地址太多，请稍后再试")
        key = secrets.token_urlsafe(32)
        self._tickets[key] = ticket
        return key

    async def ticket(self, world: str, paths: list[str], reload: str) -> str:
        """A secret for one preview, so that the agent's shell never holds the MCP token."""
        await self._remote(world, [])  # says early that no phone is there, or that the name is bad
        return self._issue(Ticket(world, paths, reload, time.monotonic() + TICKET_SECONDS))

    async def receive(self, key: str, body: AsyncIterator[bytes]) -> dict[str, Any] | None:
        """One pass; None if the address is not valid."""
        ticket = self._tickets.pop(key, None)
        if ticket is None or ticket.expires < time.monotonic():
            return None
        source = Incoming(body, asyncio.get_running_loop())
        if ticket.packs is None:
            return await self._preview(ticket, source)
        return await self._apply(ticket, source)

    # ---- First pass ----

    async def _preview(self, ticket: Ticket, source: Incoming) -> dict[str, Any]:
        files, manifests = await asyncio.to_thread(self._hash, source)
        packs = find_packs(files, manifests, ticket.paths)
        plan = make_plan(packs, await self._remote(ticket.world, [(pack.type, pack.name) for pack in packs]))
        following = Ticket(ticket.world, ticket.paths, ticket.reload, time.monotonic() + TICKET_SECONDS, packs, plan)
        return {"preview": True, "world": ticket.world, **shown(plan), "key": self._issue(following)}

    def _hash(self, source: Incoming) -> tuple[dict[str, File], dict[str, bytes]]:
        files, manifests = {}, {}
        for name, size, data in entries(source, self.limit):
            state, digest, start = mark(b""), hashlib.sha256(), b""
            while chunk := data.read(1 << 18):
                state = mark(chunk, state)
                digest.update(chunk)
                if name.endswith("manifest.json") and len(start) <= MAX_MANIFEST:
                    start += chunk
            files[name] = File(size, f"{state:016x}", digest.digest())
            if name.rpartition("/")[2] == "manifest.json":
                manifests[name] = start
        return files, manifests

    # ---- Second pass ----

    async def _apply(self, ticket: Ticket, source: Incoming) -> dict[str, Any]:
        packs, plan = ticket.packs or [], ticket.plan or {}
        async with self.nlk.turn:
            remote = await self._remote(ticket.world, [(pack.type, pack.name) for pack in packs])
            if make_plan(packs, remote) != plan:
                raise Refused("预览之后手机上的内容变了，请重新获取地址并预览")
            changed = {
                f"{pack.source}/{path}" if pack.source else path: (pack, path)
                for pack, row in zip(packs, plan["packs"], strict=True)
                for path in row["upload"]
            }
            try:
                await asyncio.to_thread(self._forward, source, changed)
                for row in plan["packs"]:
                    await self._delete(row["type"], row["name"], row["remove"])
                active = {key: [pack.name for pack in packs if pack.type == kind] for kind, key in KINDS.items()}
                await self._commit(ticket.world, active)
            except Refused as problem:
                raise Refused(f"{problem} {AGAIN}") from problem
        log.info("streamed %s files, %s bytes to the phone", plan["upload_files"], plan["upload_bytes"])
        kind = plan["reload"] if ticket.reload == "auto" else ticket.reload
        return {"applied": True, "world": ticket.world, **shown(plan)} | {
            "reload": await self._reload(ticket.world, kind, plan["python_modules"])
        }

    def _forward(self, source: Incoming, changed: dict[str, tuple[Pack, str]]) -> None:
        left = dict(changed)
        with Batch(lambda files: source.wait(self._send(files))) as batch:
            for name, _, data in entries(source, self.limit):
                if name not in left:
                    continue
                pack, path = left.pop(name)
                file = pack.files[path]
                content = data.read()
                if len(content) != file.size or hashlib.sha256(content).digest() != file.digest:
                    raise Refused(f"{name} 和预览时不一样。")
                batch.add(pack.type, pack.name, path, content, file.mark)
            if left:
                raise Refused(f"缺少预览时有的文件：{next(iter(left))}。")
            batch.flush()

    # ---- Single files ----

    async def write(self, world: str, pack: str, files: dict[str, bytes], delete: list[str], reload: str) -> dict[str, Any]:
        """Changes files of one pack. Other packs enabled in the world stay."""
        name = pack.replace("-", "").lower()
        if not re.fullmatch(r"[0-9a-f]{32}", name):
            raise Refused("pack 必须是 manifest.json 里的 header.uuid")
        for path in (*files, *delete):
            if skipped(relative(path)):
                raise Refused(f"这类文件不会同步到手机：{path}")
        if both := files.keys() & set(delete):
            raise Refused(f"同一个文件不能既写入又删除：{min(both)}")
        async with self.nlk.turn:
            remote = await self._remote(world, [(kind, name) for kind in KINDS])
            found = [item for item in remote["packs"] if item.get("exists")]
            if "manifest.json" in files:
                kind, uuid = read_manifest(files["manifest.json"], "manifest.json")
                if uuid != name:
                    raise Refused("manifest.json 里的 header.uuid 和 pack 不一致")
                if found and found[0]["type"] != kind:
                    raise Refused("不能改变已有包的类型")
            elif not found:
                raise Refused("手机上没有这个包。新的包要同时写入 manifest.json，或用 mod_push_url 推送整个目录。")
            elif "manifest.json" in delete:
                raise Refused("不能删除 manifest.json")
            else:
                kind = found[0]["type"]
            old = {file["path"]: (file["size"], file["hash"]) for item in found for file in item["files"]}
            marks = await asyncio.to_thread(lambda: {path: f"{mark(content):016x}" for path, content in files.items()})
            changed = [path for path, content in files.items() if old.get(path) != (len(content), marks[path])]
            removed = [path for path in delete if path in old]
            active = {key: list(remote.get("active", {}).get(key, [])) for key in KINDS.values()}
            enabled = name in active[KINDS[kind]]
            loop = asyncio.get_running_loop()

            def send() -> None:
                deliver = lambda files: asyncio.run_coroutine_threadsafe(self._send(files), loop).result()
                with Batch(deliver) as batch:
                    for path in changed:
                        batch.add(kind, name, path, files[path], marks[path])
                    batch.flush()

            await asyncio.to_thread(send)
            await self._delete(kind, name, removed)
            if not enabled:
                active[KINDS[kind]].append(name)
            await self._commit(world, active)
        wanted, modules = reload_for([(kind, path) for path in changed], bool(removed) or not enabled or not found)
        return {
            "world": world, "type": kind, "written": changed, "unchanged": len(files) - len(changed), "deleted": removed,
            "reload": await self._reload(world, wanted if reload == "auto" else reload, modules),
        }  # fmt: skip

    async def listing(self, world: str, pack: str) -> dict[str, Any]:
        """The packs of a world, or the files of one pack, as they are on the phone."""
        name = pack.replace("-", "").lower()
        if pack and not re.fullmatch(r"[0-9a-f]{32}", name):
            raise Refused("pack 必须是 manifest.json 里的 header.uuid")
        remote = await self._remote(world, [(kind, name) for kind in KINDS] if pack else [])
        if not pack:
            return {"world": world, "active": remote.get("active", {})}
        found = [item for item in remote["packs"] if item.get("exists")]
        if not found:
            raise Refused("手机上没有这个包")
        return {"type": found[0]["type"], "files": {file["path"]: file["size"] for file in found[0]["files"]}}

    # ---- The phone ----

    async def _phone(self, method: str, params: dict[str, Any], timeout: float = 60) -> dict[str, Any]:
        wrapped = {"device": "", "method": method, "params": params, "timeout_ms": int(timeout * 1000)}
        return await self.nlk.request("device.call", wrapped, timeout + 5)

    async def _remote(self, world: str, packs: list[tuple[str, str]]) -> dict[str, Any]:
        """sync.manifest, all pages: a reply has to fit one frame of the link."""
        request: dict[str, Any] = {
            "world": world, "packs": [{"type": kind, "name": name} for kind, name in packs], "page_bytes": PAGE_BYTES,
        }  # fmt: skip
        merged: dict[tuple[str, str], dict[str, Any]] = {}
        while True:
            page = await self._phone("sync.manifest", request)
            for item in page.get("packs", []):
                into = merged.setdefault((item["type"], item["name"]), {**item, "exists": False, "files": []})
                into["exists"] = into["exists"] or item.get("exists", False)
                into["files"] += item.get("files", [])
            following = page.get("next")
            if following is None:
                return {"packs": list(merged.values()), "active": page.get("active") or {}}
            if following == request.get("cursor"):
                raise Refused("手机返回的文件列表不完整，请重试。")
            request["cursor"] = following

    async def _send(self, files: list[dict[str, Any]]) -> None:
        await self.nlk.request("device.upload", {"device": "", "files": files, "codec": "zstd", "timeout_ms": 300_000}, 310)

    async def _delete(self, kind: str, name: str, paths: list[str]) -> None:
        if paths:
            await self._phone("sync.delete", {"type": kind, "name": name, "paths": paths})

    async def _commit(self, world: str, active: dict[str, list[str]]) -> None:
        await self._phone("sync.commit", {"world": world, **active})

    async def _reload(self, world: str, kind: str, modules: list[str]) -> dict[str, Any]:
        if kind == "none":
            return {"kind": "none"}
        state = (await self.nlk.request("device.state", {"device": ""}, 10)).get("state") or {}
        game = state.get("game") or {}
        if game.get("phase") != "in_world" or game.get("world_id") != world:
            return {"kind": kind, "skipped": True, "reason": f"the game is not in {world}; launch it to load the files"}
        only = [part for module in modules for part in ("--module", module)] if kind == "python" else []
        reply = await self.nlk.run(["reload", kind, *only], actor="MCP")
        result = {key: reply.payload[key] for key in ("data", "error") if reply.payload.get(key) is not None}
        return {"kind": kind, "ok": reply.code == 0, **result}


class Batch:
    """Files on their way to the phone, in memory (/tmp). The daemon reads them from there."""

    def __init__(self, send: Callable[[list[dict[str, Any]]], None]):
        self._send = send
        self._files: list[dict[str, Any]] = []
        self._bytes = 0

    def __enter__(self) -> Batch:
        self._directory = tempfile.TemporaryDirectory(prefix="nlk-push-")
        return self

    def __exit__(self, *_: object) -> None:
        self._directory.cleanup()

    def add(self, kind: str, name: str, path: str, content: bytes, hashed: str) -> None:
        if self._files and (self._bytes + len(content) > BATCH_BYTES or len(self._files) >= BATCH_FILES):
            self.flush()
        local = Path(self._directory.name) / str(len(self._files))
        try:
            local.write_bytes(content)
        except OSError as problem:
            raise Refused(f"服务器的临时空间不够：{problem.strerror}。") from problem
        self._bytes += len(content)
        self._files.append({"local": str(local), "type": kind, "name": name, "path": path, "size": len(content), "hash": hashed})

    def flush(self) -> None:
        if self._files:
            self._send(self._files)
            for file in self._files:
                Path(file["local"]).unlink()
            self._files, self._bytes = [], 0
