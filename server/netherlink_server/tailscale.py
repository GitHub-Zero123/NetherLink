"""Drives the Tailscale container next to this one through its socket.

Signing in works with a link: tailscaled asks its control server for one, the owner opens it in any
browser, and the control server tells tailscaled when it is done. Nothing calls back to this server.
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import re
import socket
import struct
import subprocess
from pathlib import Path
from typing import Any

from .config import Config

log = logging.getLogger("netherlink.tailscale")

CONSOLE_HTTPS = 8443
OPERATOR = "netherlink"


def _run(config: Config, *args: str, timeout: float = 10) -> tuple[int, str]:
    command = ["tailscale", f"--socket={config.tailscale_socket}", *args]
    try:
        done = subprocess.run(
            command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout
        )
        return done.returncode, done.stdout.decode(errors="replace")
    except subprocess.TimeoutExpired as late:
        return -1, (late.stdout or b"").decode(errors="replace")
    except OSError as error:
        return -1, str(error)


def _json(config: Config, *args: str) -> dict[str, Any]:
    if not config.tailscale_socket:
        return {}
    try:
        value = json.loads(_run(config, *args)[1])
        return value if isinstance(value, dict) else {}
    except ValueError:
        return {}


def status(config: Config) -> dict[str, Any]:
    """`tailscale status --json`, or {} without Tailscale."""
    return _json(config, "status", "--json", "--peers=false")


def phone_address(config: Config, state: dict[str, Any]) -> str:
    """Where the phone reaches nlk; empty if nobody told us."""
    host = config.public_address
    if not host and state.get("BackendState") == "Running":
        host = next((ip for ip in (state.get("Self") or {}).get("TailscaleIPs") or [] if "." in ip), "")
    return host if not host or ":" in host else f"{host}:{config.phone_port}"


def public_url(config: Config, state: dict[str, Any]) -> str:
    """The https address of this machine, without a port; empty if unknown."""
    return config.public_url or tailnet_url(state)


def tailnet_url(state: dict[str, Any]) -> str:
    name = ((state.get("Self") or {}).get("DNSName") or "").rstrip(".")
    return f"https://{name}" if name and state.get("BackendState") == "Running" else ""


def _own_uid() -> int:
    """This process's user as other processes see it. Platforms that emulate the image's user
    (proot) make getuid() say something else."""
    ours, theirs = socket.socketpair()
    with ours, theirs:
        return struct.unpack("3i", ours.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[1]


def _allow_ourselves(directory: Path) -> tuple[Path, dict[str, str]]:
    """Lets this process control its tailscaled even where the two seem to be different users.

    tailscaled obeys its own user, root and one named operator. It looks the name up with getent,
    so a getent that knows this one name spares changing /etc/passwd. Returns its config and environment.
    """
    getent = directory / "bin" / "getent"
    getent.parent.mkdir(mode=0o700, exist_ok=True)
    uid = _own_uid()
    getent.write_text(
        f'#!/bin/sh\nfor name; do :; done\n[ "$name" = {OPERATOR} ] && echo "{OPERATOR}:x:{uid}:{uid}::/tmp:/bin/sh"\n'
    )
    getent.chmod(0o700)
    settings = directory / "config.json"
    settings.write_text(json.dumps({"Version": "alpha0", "Locked": False, "OperatorUser": OPERATOR}))
    return settings, {"PATH": f"{getent.parent}:{os.environ.get('PATH', os.defpath)}"}


async def supervise(config: Config) -> None:
    """Runs tailscaled in this container, for platforms that allow only one."""
    path, state = Path(config.tailscale_socket), config.tailscale_state
    for directory in (path.parent, state):
        directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    settings, environment = _allow_ourselves(path.parent)
    while True:
        process = await asyncio.create_subprocess_exec(
            "tailscaled", f"--config={settings}", "--tun=userspace-networking", f"--statedir={state}", f"--socket={path}",
            stdin=asyncio.subprocess.DEVNULL, stdout=asyncio.subprocess.DEVNULL, stderr=asyncio.subprocess.DEVNULL,
            env=environment | {"HOME": str(state)},
        )  # fmt: skip
        try:
            code = await process.wait()
        except asyncio.CancelledError:
            process.terminate()
            try:
                await asyncio.wait_for(process.wait(), 5)
            except TimeoutError:
                process.kill()
                await process.wait()
            raise
        log.warning("tailscaled exited with code %s, restarting", code)
        await asyncio.sleep(3)


def connect(config: Config, key: str = "") -> str:
    """Starts signing in. Returns "" if connected, else the link to open; raises ValueError without either."""
    args = ["up", "--reset", "--timeout=8s", f"--hostname={config.tailscale_hostname}"]
    if config.tailscale_state:
        args.append(f"--operator={OPERATOR}")  # --reset would drop it
    if config.tailscale_login_server:
        args.append(f"--login-server={config.tailscale_login_server}")
    if key:
        args.append(f"--auth-key={key}")
    # Without a key this prints the link and waits. Giving up leaves tailscaled waiting for the owner.
    code, output = _run(config, *args, timeout=15)
    state = status(config)
    if state.get("BackendState") == "Running":
        return ""
    if link := state.get("AuthURL"):
        return link
    # The command only reports its timeout; tailscaled knows what went wrong.
    reasons = [text for text in state.get("Health") or [] if "error" in text]
    raise ValueError((reasons or [output.strip() or f"tailscale up failed with exit code {code}"])[0][-400:])


def disconnect(config: Config) -> None:
    code, output = _run(config, "logout", timeout=20)
    if code != 0:
        raise ValueError(output.strip()[-400:] or "tailscale logout failed")


class Publisher:
    """Once signed in, puts MCP on the internet and the console on the tailnet."""

    def __init__(self, config: Config):
        self.config = config
        self.problem = ""

    async def follow(self) -> None:
        if self.config.tailscale_key:
            await self._first_sign_in()
        while True:
            state = await asyncio.to_thread(status, self.config)
            if state.get("BackendState") == "Running":
                await asyncio.to_thread(self.publish)
            else:
                self.problem = ""
            await asyncio.sleep(30 if self.problem else 5)

    async def _first_sign_in(self) -> None:
        for _ in range(30):
            state = (await asyncio.to_thread(status, self.config)).get("BackendState")
            if state == "NeedsLogin":
                try:
                    await asyncio.to_thread(connect, self.config, self.config.tailscale_key)
                except ValueError as error:
                    log.warning("signing in with TS_AUTHKEY failed: %s", error)
                return
            if state in ("Running", "Stopped"):
                return
            await asyncio.sleep(1)

    def publish(self) -> None:
        served = _json(self.config, "serve", "status", "--json")
        wanted = [
            ("serve", CONSOLE_HTTPS, self.config.console_port, True),
            ("funnel", 443, self.config.mcp_port, any(key.endswith(":443") for key in served.get("AllowFunnel") or {})),
        ]
        if self.config.public_url:
            wanted.pop()  # something else publishes MCP
        problems = []
        for command, port, target, allowed in wanted:
            proxy = f"http://127.0.0.1:{target}"
            sites = [site for name, site in (served.get("Web") or {}).items() if name.endswith(f":{port}")]
            if allowed and any((site.get("Handlers") or {}).get("/", {}).get("Proxy") == proxy for site in sites):
                continue
            # If the tailnet does not allow this yet, the command prints a link to allow it and waits.
            code, output = _run(self.config, command, "--bg", "--yes", f"--https={port}", proxy, timeout=15)
            if code != 0:
                problems.append(output.strip()[-600:] or f"tailscale {command} failed")
        if (problem := "\n".join(problems)) != self.problem:
            self.problem = problem
            log.warning("%s", problem) if problem else log.info("published through Tailscale")

    def report(self) -> dict[str, Any]:
        """For the console's dialog."""
        if not self.config.tailscale_socket:
            return {"available": False}
        state = status(self.config)
        url, inside = public_url(self.config, state), tailnet_url(state)
        link = re.search(r"https://login\.tailscale\.com/\S+", self.problem)
        enable = link.group() if link else ""
        if not enable and "HTTPS must be enabled" in self.problem:
            enable = "https://login.tailscale.com/admin/dns"
        return {
            "available": True,
            "state": state.get("BackendState") or "Unavailable",
            "login": state.get("AuthURL") or "",
            "phone": phone_address(self.config, state),
            "mcp": f"{url}/mcp" if url else "",
            "console": f"{inside}:{CONSOLE_HTTPS}/" if inside else "",
            "problem": self.problem,
            "enable": enable,
        }
