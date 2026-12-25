import asyncio
import json
import os
import socket
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

import pytest

from netherlink_server.credentials import Credentials, Store

HERE = Path(__file__).parent
TOKEN = "t" * 40
PASSWORD = "correct horse battery"


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


class Running:
    def __init__(self, root: Path, allow: str = "read,control", **env: str):
        self.home, self.mods, self.site = root / "home", root / "mods", root / "site"
        for path in (self.home, self.mods / "shop" / "behavior", self.site):
            path.mkdir(parents=True)
        for name in ("index.html", "login.html", "login.js", "style.css", "app.js"):
            (self.site / name).write_text(f"<{name}>")
        (self.mods / "shop" / ".mcdev.json").write_text("{}")
        self.mcp_port, self.console_port = free_port(), free_port()
        self.mcp, self.console = (f"http://127.0.0.1:{port}" for port in (self.mcp_port, self.console_port))
        settings = {
            "PATH": os.environ["PATH"], "NLK_BIN": str(HERE / "fake_nlk.py"), "NLK_HOME": str(self.home),
            "UPLOAD_DIR": str(self.mods), "PUBLIC_URL": "https://nlk.example", "CONSOLE_SITE": str(self.site), "PUBLIC_ADDR": "100.64.0.9",
            "MCP_PORT": str(self.mcp_port), "CONSOLE_PORT": str(self.console_port),
            "CONSOLE_INSECURE": "1", "PYTHONPATH": str(HERE.parent),
        }  # fmt: skip
        self.env = settings | env
        self.store = Store(self.home)
        self.store._write(Credentials(TOKEN, tuple(allow.split(",")), "owner", PASSWORD))
        self.process = subprocess.Popen([sys.executable, "-m", "netherlink_server"], env=self.env)
        for _ in range(100):
            try:
                urllib.request.urlopen(self.console + "/healthz", timeout=1).close()
                return
            except OSError:
                time.sleep(0.1)
        self.stop()
        raise RuntimeError("The server did not start")

    def calls(self) -> list[dict]:
        path = self.home / "calls.jsonl"
        return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []

    def ctl(self, *args: str) -> subprocess.CompletedProcess:
        command = [sys.executable, "-m", "netherlink_server.ctl", *args]
        return subprocess.run(command, env=self.env, capture_output=True, text=True, timeout=20)

    def stop(self) -> int:
        self.process.terminate()
        return self.process.wait(15)


@pytest.fixture
def start(tmp_path):
    running = []

    def run(**env: str) -> Running:
        running.append(Running(tmp_path / str(len(running)), **env))
        return running[-1]

    yield run
    for server in running:
        if server.process.poll() is None:
            server.stop()


@pytest.fixture
def use_tools():
    """Calls MCP tools through the official client: use_tools(server, async function(session))."""
    import httpx
    from mcp.client.session import ClientSession
    from mcp.client.streamable_http import streamable_http_client

    def run(server: Running, body, token: str = TOKEN):
        async def session():
            headers = {"Authorization": f"Bearer {token}"}
            async with httpx.AsyncClient(headers=headers, timeout=40) as http:
                async with streamable_http_client(server.mcp + "/mcp", http_client=http) as streams:
                    async with ClientSession(*streams[:2]) as client:
                        await client.initialize()
                        return await body(client)

        return asyncio.run(session())

    return run
