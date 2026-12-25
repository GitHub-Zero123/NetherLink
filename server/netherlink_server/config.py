"""Deployment settings from the environment. What the owner changes at run time is in credentials.py."""

from __future__ import annotations

import os
import re
from collections.abc import Mapping
from dataclasses import dataclass
from pathlib import Path


class ConfigError(Exception):
    pass


@dataclass(frozen=True)
class Config:
    home: Path = Path("/data")
    # Mod files that agents push. Meant to be in memory: nothing here outlives the container.
    uploads: Path = Path("/tmp/netherlink-mods")
    upload_limit: int = 256 * 1024 * 1024
    nlk: str = "nlk"
    listen: str = "nl+tcp://127.0.0.1:47100"
    public_address: str = ""
    public_url: str = ""
    tailscale_socket: str = ""
    tailscale_key: str = ""
    tailscale_hostname: str = "netherlink"
    tailscale_login_server: str = ""
    run_daemon: bool = True
    bind: str = "127.0.0.1"
    mcp_port: int = 8080
    console_bind: str = "127.0.0.1"
    console_port: int = 8081
    console_insecure: bool = False
    site: Path = Path("/opt/netherlink/site")

    @property
    def phone_port(self) -> str:
        return self.listen.rpartition(":")[2]


def _flag(env: Mapping[str, str], name: str, default: bool) -> bool:
    value = env.get(name, "").strip().lower()
    return default if not value else value in ("1", "true", "yes", "on")


def load(env: Mapping[str, str] = os.environ) -> Config:
    text = lambda name, default: env.get(name, "").strip() or default
    try:
        config = Config(
            home=Path(text("NLK_HOME", "/data")),
            uploads=Path(text("UPLOAD_DIR", "/tmp/netherlink-mods")),
            upload_limit=int(text("UPLOAD_LIMIT_MB", "256")) * 1024 * 1024,
            nlk=text("NLK_BIN", "nlk"),
            listen=text("NLK_LISTEN", Config.listen),
            public_address=text("PUBLIC_ADDR", ""),
            public_url=text("PUBLIC_URL", "").rstrip("/"),
            tailscale_socket=text("TAILSCALE_SOCKET", ""),
            tailscale_key=text("TS_AUTHKEY", ""),
            tailscale_hostname=text("TS_HOSTNAME", "netherlink"),
            tailscale_login_server=text("TS_LOGIN_SERVER", ""),
            run_daemon=_flag(env, "NLK_DAEMON", True),
            bind=text("BIND", "127.0.0.1"),
            mcp_port=int(text("MCP_PORT", "8080")),
            console_bind=text("CONSOLE_BIND", "127.0.0.1"),
            console_port=int(text("CONSOLE_PORT", "8081")),
            console_insecure=_flag(env, "CONSOLE_INSECURE", False),
            site=Path(text("CONSOLE_SITE", "/opt/netherlink/site")),
        )
    except ValueError as error:
        raise ConfigError(str(error)) from error
    if config.public_url and not re.fullmatch(r"https://[^/\s]+", config.public_url):
        raise ConfigError("PUBLIC_URL must look like https://host")
    return config
