"""The credentials the owner can read and change from the docker command line (nlkctl).

One private file on the data volume, readable on purpose: whoever can run commands in this container
controls it anyway, and the owner wants to look the values up. The server reads it again when it
changes, so a new token or password counts at once.
"""

from __future__ import annotations

import contextlib
import fcntl
import hashlib
import hmac
import json
import os
import re
import secrets
import tempfile
from collections.abc import Mapping
from dataclasses import asdict, dataclass, replace
from pathlib import Path

GROUPS = ("read", "control", "exec", "sync", "worlds")
MIN_TOKEN, MIN_PASSWORD = 32, 12


@dataclass(frozen=True)
class Credentials:
    mcp_token: str
    mcp_allow: tuple[str, ...]
    console_user: str
    console_password: str

    def check(self) -> Credentials:
        if not re.fullmatch(rf"[A-Za-z0-9._~+/=-]{{{MIN_TOKEN},256}}", self.mcp_token):
            raise ValueError(f"MCP token: {MIN_TOKEN} to 256 letters, digits or ._~+/=-")
        if unknown := set(self.mcp_allow) - set(GROUPS):
            raise ValueError(f"Unknown group {', '.join(sorted(unknown))}; there are {', '.join(GROUPS)}")
        if not self.console_user or len(self.console_user) > 64 or not self.console_user.isprintable():
            raise ValueError("User name: 1 to 64 visible characters")
        if not MIN_PASSWORD <= len(self.console_password) <= 256 or not self.console_password.isprintable():
            raise ValueError(f"Password: {MIN_PASSWORD} to 256 visible characters")
        return self

    def console_key(self) -> str:
        """Changes with the user name or password, which ends every session."""
        return hashlib.sha256(json.dumps([self.console_user, self.console_password]).encode()).hexdigest()


def same(given: str, expected: str) -> bool:
    digest = lambda text: hashlib.sha256(text.encode("utf-8", "surrogatepass")).digest()
    return hmac.compare_digest(digest(given), digest(expected))


def new_token() -> str:
    return secrets.token_hex(32)


def new_password() -> str:
    return "-".join(secrets.token_hex(3) for _ in range(4))


class Store:
    def __init__(self, home: Path):
        self.path = home / "server.json"
        self._read: tuple[object, Credentials] | None = None

    def get(self) -> Credentials:
        state = self.path.stat()
        version = (state.st_ino, state.st_mtime_ns, state.st_size)
        if self._read is None or self._read[0] != version:
            data = json.loads(self.path.read_text())
            data["mcp_allow"] = tuple(data["mcp_allow"])
            self._read = (version, Credentials(**data).check())
        return self._read[1]

    def create(self) -> bool:
        """Makes up credentials on the first start."""
        with self._locked():
            if self.path.exists():
                return False
            self._write(Credentials(new_token(), ("read", "control", "sync"), "admin", new_password()))
            return True

    def change(self, **values: object) -> Credentials:
        with self._locked():
            changed = replace(self.get(), **values).check()
            self._write(changed)
            return changed

    def preset(self, env: Mapping[str, str]) -> None:
        """Values the deployment fixes win over the file at every start."""
        names = {"mcp_token": "MCP_TOKEN", "console_user": "CONSOLE_USER", "console_password": "CONSOLE_PASSWORD"}
        values: dict[str, object] = {field: env[name] for field, name in names.items() if env.get(name)}
        if env.get("MCP_ALLOW"):
            values["mcp_allow"] = tuple(filter(None, re.split(r"[\s,]+", env["MCP_ALLOW"])))
        if values:
            self.change(**values)

    @contextlib.contextmanager
    def _locked(self):
        with open(self.path.with_suffix(".lock"), "w") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            yield

    def _write(self, value: Credentials) -> None:
        handle, temporary = tempfile.mkstemp(dir=self.path.parent, prefix=".server-")  # mode 0600
        try:
            with os.fdopen(handle, "w") as out:
                json.dump(asdict(value), out, ensure_ascii=False, indent=2)
            os.replace(temporary, self.path)
        except BaseException:
            os.unlink(temporary)
            raise
