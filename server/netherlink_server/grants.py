"""Agents that signed in with OAuth: which programs hold tokens, in one private file on the data volume.

Only hashes of the tokens are kept. The server and nlkctl both change the file, so every change
reads it again under a lock.
"""

from __future__ import annotations

import base64
import contextlib
import fcntl
import hashlib
import hmac
import json
import os
import secrets
import tempfile
import time
from pathlib import Path
from typing import Any

ACCESS_SECONDS = 3600
IDLE_SECONDS = 90 * 24 * 3600  # signed out after this long without use
RETRY_SECONDS = 120  # a refresh whose answer got lost may be repeated this long
MAX_GRANTS = 50


def _hash(token: str) -> str:
    return hashlib.sha256(token.encode("utf-8", "surrogatepass")).hexdigest()


class Grants:
    def __init__(self, home: Path):
        self.path = home / "oauth.json"
        self._read: tuple[object, dict[str, Any]] | None = None

    # ---- The file ----

    def _data(self) -> dict[str, Any]:
        try:
            state = self.path.stat()
        except FileNotFoundError:
            return {"key": "", "grants": {}}
        version = (state.st_ino, state.st_mtime_ns, state.st_size)
        if self._read is None or self._read[0] != version:
            self._read = (version, json.loads(self.path.read_text()))
        return self._read[1]

    @contextlib.contextmanager
    def _change(self):
        with open(self.path.with_suffix(".lock"), "w") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            data = json.loads(json.dumps(self._data()))
            now = time.time()
            data["grants"] = {name: grant for name, grant in data["grants"].items() if grant["used"] + IDLE_SECONDS > now}
            yield data
            handle, temporary = tempfile.mkstemp(dir=self.path.parent, prefix=".oauth-")  # mode 0600
            try:
                with os.fdopen(handle, "w") as out:
                    json.dump(data, out, ensure_ascii=False)
                os.replace(temporary, self.path)
            except BaseException:
                os.unlink(temporary)
                raise

    # ---- Signed values, so that strangers who register or start a sign-in take no space here ----

    def _mac(self, purpose: str, text: str) -> str:
        if not (key := self._data()["key"]):
            with self._change() as data:
                data["key"] = data["key"] or secrets.token_hex(32)
            key = self._data()["key"]
        return hmac.new(bytes.fromhex(key), f"{purpose}\0{text}".encode(), hashlib.sha256).hexdigest()

    def seal(self, purpose: str, value: dict[str, Any]) -> str:
        raw = json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode()
        body = base64.urlsafe_b64encode(raw).decode().rstrip("=")
        return f"{body}.{self._mac(purpose, body)}"

    def unseal(self, purpose: str, text: str) -> dict[str, Any] | None:
        body, _, mac = text.partition(".")
        if not text.isascii() or not hmac.compare_digest(mac, self._mac(purpose, body)):
            return None
        return json.loads(base64.urlsafe_b64decode(body + "=" * (-len(body) % 4)))

    def secret(self, client_id: str) -> str:
        return self._mac("secret", client_id)

    # ---- Grants ----

    def add(self, login: str, client_id: str, name: str, target: str, scopes: list[str]) -> tuple[str, str]:
        """A program the owner let in. login is the console login used; a new one ends the grant."""
        now = int(time.time())
        with self._change() as data:
            grants = data["grants"]
            while len(grants) >= MAX_GRANTS:
                del grants[min(grants, key=lambda key: grants[key]["used"])]
            grant = grants[secrets.token_hex(4)] = {
                "login": login, "client": client_id, "name": name, "target": target, "scopes": scopes,
                "created": now, "used": now, "access": {}, "refresh": {},
            }  # fmt: skip
            return self._issue(grant, now)

    @staticmethod
    def _issue(grant: dict[str, Any], now: int) -> tuple[str, str]:
        access, refresh = secrets.token_urlsafe(32), secrets.token_urlsafe(32)
        grant["used"] = now
        grant["access"] = {key: end for key, end in grant["access"].items() if end > now} | {_hash(access): now + ACCESS_SECONDS}
        # The value is when it was used, 0 while it is fresh. Used ones are remembered to notice theft.
        grant["refresh"] = dict(list(grant["refresh"].items())[-50:]) | {_hash(refresh): 0}
        return access, refresh

    def _find(self, kind: str, token: str, login: str) -> tuple[str, dict[str, Any]] | None:
        key = _hash(token)
        for name, grant in self._data()["grants"].items():
            if key in grant[kind] and grant["login"] == login and grant["used"] + IDLE_SECONDS > time.time():
                return name, grant
        return None

    def valid(self, access: str, login: str) -> bool:
        found = self._find("access", access, login)
        return found is not None and found[1]["access"][_hash(access)] > time.time()

    def owner(self, access: str, login: str) -> str:
        """The client an access token was given to, or nothing."""
        found = self._find("access", access, login)
        return found[1]["client"] if found else ""

    def scopes(self, refresh: str, client_id: str, login: str) -> list[str] | None:
        """What a refresh token stands for, or None if it is not good."""
        found = self._find("refresh", refresh, login)
        if found is None or found[1]["client"] != client_id:
            return None
        used = found[1]["refresh"][_hash(refresh)]
        if used and used + RETRY_SECONDS < time.time():
            self.remove(found[0])  # somebody else has a copy of it
            return None
        return found[1]["scopes"]

    def renew(self, refresh: str, login: str) -> tuple[str, str] | None:
        found = self._find("refresh", refresh, login)
        if found is None:
            return None
        now = int(time.time())
        with self._change() as data:
            grant = data["grants"].get(found[0])
            if grant is None:
                return None
            grant["refresh"][_hash(refresh)] = grant["refresh"].get(_hash(refresh)) or now
            return self._issue(grant, now)

    def remove_token(self, token: str, client_id: str) -> None:
        for name, grant in self._data()["grants"].items():
            if grant["client"] == client_id and (_hash(token) in grant["access"] or _hash(token) in grant["refresh"]):
                return self.remove(name)

    def remove(self, name: str) -> None:
        with self._change() as data:
            data["grants"].pop(name, None)

    def clear(self) -> int:
        with self._change() as data:
            count = len(data["grants"])
            data["grants"] = {}
        return count

    def list(self, login: str) -> dict[str, dict[str, Any]]:
        now = time.time()
        return {
            name: grant for name, grant in self._data()["grants"].items()
            if grant["login"] == login and grant["used"] + IDLE_SECONDS > now
        }  # fmt: skip
