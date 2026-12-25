"""Runs nlk for both services and keeps its daemon alive.

Arguments never pass through a shell. Callers are remote, so every command line is checked against
nlk's own schema first, and options that name files on this machine are refused.
"""

from __future__ import annotations

import asyncio
import base64
import contextlib
import json
import logging
import os
import re
import signal
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from . import tailscale
from .config import Config

log = logging.getLogger("netherlink.nlk")

COMMANDS = frozenset(
    "act devices exec fps input launch logs observe pair profile reload shot status stop test ui world".split()
)
# These run beside others; everything else takes turns, because it changes the game.
READS = frozenset("devices fps logs observe status".split())
FILE_OPTIONS = frozenset({"--file", "--args-file", "--output", "--project", "--config", "--set"})
NO_POSITIONALS = frozenset({"exec", "test", "act"})  # they name a file or stdin
MAX_ARGUMENTS = 2_000_000
MAX_IMAGE = 16 * 1024 * 1024


class Refused(Exception):
    """The caller asked for something this server does not allow."""


@dataclass
class Reply:
    code: int
    payload: dict[str, Any]
    image: bytes | None = None
    image_type: str = "image/png"

    @property
    def data(self) -> dict[str, Any]:
        value = self.payload.get("data")
        return value if isinstance(value, dict) else {}

    def to_json(self) -> dict[str, Any]:
        result: dict[str, Any] = {"code": self.code, "payload": self.payload}
        if self.image:
            result["image"] = {"type": self.image_type, "data": base64.b64encode(self.image).decode()}
        return result


@dataclass
class Parsed:
    command: str
    options: dict[str, list[str]] = field(default_factory=dict)
    positionals: list[str] = field(default_factory=list)


class Nlk:
    def __init__(self, config: Config):
        self.config = config
        self._schema: dict[str, Any] = {}
        self.turn = asyncio.Lock()  # held by whatever changes the game
        self._reads = asyncio.Semaphore(4)

    # ---- Checking ----

    async def load_schema(self) -> None:
        code, output = await self._spawn(["schema", "--json"], "WEB", 20, self.config.home)
        if code != 0:
            raise RuntimeError(f"nlk schema failed with exit code {code}")
        data = json.loads(output)["data"]
        common = data["global_options"]
        for command in data["commands"]:
            options = {}
            for option in common + command["options"]:
                options[option["name"]] = option
                if "short" in option:
                    options[option["short"]] = option
            self._schema[command["name"]] = options

    def check(self, args: list[str]) -> Parsed:
        """Reads the arguments the way nlk does and refuses what remote callers may not use."""
        if not args or args[0] not in COMMANDS:
            if args[:1] == ["sync"]:
                raise Refused("服务器不保存 Mod 文件，请让 Agent 直接推送到手机")
            raise Refused(f"不允许的命令：{args[0] if args else ''}")
        if sum(map(len, args)) > MAX_ARGUMENTS or any("\0" in arg for arg in args):
            raise Refused("参数无效")
        parsed = Parsed(args[0])
        known = self._schema[parsed.command]
        rest = iter(args[1:])
        for token in rest:
            if token == "--":
                parsed.positionals.extend(rest)
                break
            number = parsed.command == "input" and parsed.positionals and re.match(r"-[0-9.]", token)
            if len(token) < 2 or token[0] != "-" or number:
                parsed.positionals.append(token)
                continue
            name, equals, value = token.partition("=") if token.startswith("--") else (token, "", "")
            option = known.get(name)
            if option is None:
                raise Refused(f"未知选项：{name}")
            if option["name"] in FILE_OPTIONS:
                raise Refused(f"服务器不允许使用 {option['name']}")
            if option["takes_value"] and not equals:
                value = next(rest, None)
                if value is None:
                    raise Refused(f"{name} 缺少参数")
            parsed.options.setdefault(option["name"], []).append(value)

        if parsed.command in NO_POSITIONALS and parsed.positionals:
            raise Refused(f"{parsed.command} 只接受直接传入的代码")
        if parsed.command == "pair" and set(parsed.options) & {"--usb", "--serial", "--wait"}:
            raise Refused("服务器只支持用配对码配对")
        return parsed

    # ---- Running ----

    async def _spawn(self, args: list[str], actor: str, timeout: float, cwd: Path) -> tuple[int, bytes]:
        process = await asyncio.create_subprocess_exec(
            self.config.nlk,
            *args,
            stdin=asyncio.subprocess.DEVNULL,
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.DEVNULL,
            cwd=cwd,
            env=self._environment(actor),
        )
        try:
            output, _ = await asyncio.wait_for(process.communicate(), timeout)
        except BaseException:
            with contextlib.suppress(ProcessLookupError):
                process.kill()
            await process.wait()
            raise
        return process.returncode or 0, output

    def _environment(self, actor: str) -> dict[str, str]:
        # Not the whole environment: this process holds the console's and MCP's secrets.
        kept = {key: os.environ[key] for key in ("PATH", "HOME", "LANG", "LC_ALL", "TZ") if key in os.environ}
        return kept | {"NLK_HOME": str(self.config.home), "NLK_LISTEN": self.config.listen, "NLK_ACTOR": actor}

    async def run(self, args: list[str], device: str = "", actor: str = "WEB") -> Reply:
        parsed = self.check(args)
        extra = ["--json"]
        if device:
            if len(device) > 128 or "\0" in device:
                raise Refused("设备无效")
            extra += ["--device", device]
        command = [args[0], *extra, *args[1:]]
        try:
            limit = float(parsed.options.get("--timeout", ["120"])[0]) + 30
        except ValueError:
            raise Refused("--timeout 必须是数字") from None
        async with self._reads if parsed.command in READS else self.turn:
            # Screenshots and log files land in the working directory, which goes away afterwards.
            with tempfile.TemporaryDirectory(prefix="nlk-") as directory:
                try:
                    code, output = await self._spawn(command, actor, min(limit, 900), Path(directory))
                except TimeoutError:
                    return Reply(5, {"ok": False, "error": {"code": "timeout", "message": "nlk 没有在限定时间内返回"}})
                try:
                    payload = json.loads(output)
                except ValueError:
                    return Reply(code or 1, {"ok": False, "error": {"message": "nlk 返回了无法识别的内容"}})
                reply = Reply(code, payload)
                self._attach_image(reply, Path(directory))
        await self._publish_address(reply)
        return reply

    @staticmethod
    def _attach_image(reply: Reply, directory: Path) -> None:
        shot = reply.data if reply.payload.get("command") == "shot" else reply.data.get("shot")
        if not isinstance(shot, dict) or not isinstance(shot.get("path"), str):
            return
        path = Path(shot["path"]).resolve()
        if path.is_relative_to(directory.resolve()) and path.is_file() and path.stat().st_size <= MAX_IMAGE:
            reply.image = path.read_bytes()
            reply.image_type = "image/jpeg" if path.suffix.lower() in (".jpg", ".jpeg") else "image/png"
        shot["path"] = path.name  # the file is gone by the time anybody reads this

    async def _publish_address(self, reply: Reply) -> None:
        """nlk names its own interfaces in pairing replies; the phone needs the address it can reach."""
        data = reply.data
        local = data.get("address")
        if not isinstance(local, str) or "code" not in data:
            return
        state = await asyncio.to_thread(tailscale.status, self.config)
        if not (address := tailscale.phone_address(self.config, state)):
            return
        reply.payload = _replace(reply.payload, local, address)
        data = reply.data
        data["addresses"] = [address.rpartition(":")[0]]
        if isinstance(data.get("uri"), str):
            head, *rest = re.split(r"&ep=[^&]*", data["uri"])
            data["uri"] = head + "&ep=nl%2Btcp://" + address + "".join(rest)

    # ---- Daemon ----

    def daemon_info(self) -> dict[str, Any] | None:
        try:
            info = json.loads((self.config.home / "daemon.json").read_text())
            return info if isinstance(info.get("port"), int) and isinstance(info.get("token"), str) else None
        except (OSError, ValueError, AttributeError):
            return None

    async def request(self, method: str, params: dict[str, Any], timeout: float) -> dict[str, Any]:
        """Like call, but says what went wrong."""
        try:
            reply = await asyncio.wait_for(self._exchange(method, params), timeout)
        except TimeoutError:
            reply = {"error": {"message": "手机没有在限定时间内回应"}}
        if reply is None:
            raise Refused("nlk 正在启动或已停止，请稍后再试。")
        if not reply.get("ok"):
            problem = reply.get("error") or {}
            if problem.get("code") == "device_offline":
                raise Refused("手机没有连接。请让用户打开手机上的 NetherLink App；还没配对的话，在网页后台里点“连接设备”。")
            raise Refused(" ".join(filter(None, (problem.get("message", "手机拒绝了请求"), problem.get("hint")))))
        result = reply.get("result")
        return result if isinstance(result, dict) else {}

    async def call(self, method: str, params: dict[str, Any]) -> dict[str, Any] | None:
        """One request to the daemon; None if it is not there or refuses."""
        reply = await self._exchange(method, params)
        return reply.get("result") if reply and reply.get("ok") else None

    async def _exchange(self, method: str, params: dict[str, Any]) -> dict[str, Any] | None:
        """The daemon listens on a loopback control port."""
        info = self.daemon_info()
        if not info:
            return None
        writer = None
        try:
            reader, writer = await asyncio.open_connection("127.0.0.1", info["port"])
            body = json.dumps({"token": info["token"], "method": method, "params": params}).encode()
            writer.write(len(body).to_bytes(4, "big") + body)
            await writer.drain()
            size = int.from_bytes(await reader.readexactly(4), "big")
            if size > 64 * 1024 * 1024:
                return None
            reply = json.loads(await reader.readexactly(size))
            return reply if isinstance(reply, dict) else None
        except (OSError, EOFError, ValueError):
            return None
        finally:
            if writer:
                writer.close()

    async def supervise(self) -> None:
        """Keeps `nlk daemon run` alive until cancelled."""
        while True:
            process = await asyncio.create_subprocess_exec(
                self.config.nlk, "daemon", "run",
                stdin=asyncio.subprocess.DEVNULL,
                stdout=asyncio.subprocess.DEVNULL,
                cwd=self.config.home,
                env=self._environment("SERVER"),
            )  # fmt: skip
            log.info("daemon started, pid %s", process.pid)
            try:
                code = await process.wait()
            except asyncio.CancelledError:
                # `daemon stop` tells the phone goodbye and removes daemon.json; a signal does neither.
                with contextlib.suppress(Exception):
                    await self._spawn(["daemon", "stop"], "SERVER", 5, self.config.home)
                try:
                    await asyncio.wait_for(process.wait(), 5)
                except TimeoutError:
                    process.send_signal(signal.SIGKILL)
                    await process.wait()
                raise
            log.warning("daemon exited with code %s, restarting", code)
            await asyncio.sleep(2)

    async def ready(self, timeout: float = 15) -> bool:
        for _ in range(int(timeout / 0.1)):
            if await self.call("daemon.status", {}) is not None:
                return True
            await asyncio.sleep(0.1)
        return False


def _replace(value: Any, old: str, new: str) -> Any:
    if isinstance(value, str):
        return value.replace(old, new)
    if isinstance(value, list):
        return [_replace(item, old, new) for item in value]
    if isinstance(value, dict):
        return {key: _replace(item, old, new) for key, item in value.items()}
    return value


class Activity:
    """Shares one waiting connection to the daemon between any number of browser tabs.

    The daemon allows 16 readers and keeps one that hung up until something happens, so tabs must
    not wait there themselves.
    """

    def __init__(self, nlk: Nlk):
        self._nlk = nlk
        self._cursor = 0
        self._changed = asyncio.Condition()

    async def _set(self, cursor: int) -> None:
        async with self._changed:
            if cursor != self._cursor:
                self._cursor = cursor
                self._changed.notify_all()

    async def follow(self) -> None:
        while True:
            state = await self._nlk.call("activity.wait", {"after": self._cursor})
            if state is None:
                await self._set(0)
                await asyncio.sleep(1)
            else:
                await self._set(int(state["cursor"]))

    async def after(self, cursor: int, timeout: float = 25) -> dict[str, Any] | None:
        """What happened since cursor, or None if nothing did within the timeout."""
        async with self._changed:
            with contextlib.suppress(TimeoutError):
                await asyncio.wait_for(self._changed.wait_for(lambda: self._cursor != cursor), timeout)
            current = self._cursor
        if current == cursor:
            return None
        gone = {"cursor": 0, "devices": [], "events": []}
        if current == 0:
            return gone
        # The daemon answers at once, because this cursor is not its latest.
        try:
            return await asyncio.wait_for(self._nlk.call("activity.wait", {"after": cursor}), 5) or gone
        except TimeoutError:
            return None
