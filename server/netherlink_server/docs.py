"""Mod documentation from mcdk-assistant (https://github.com/GitHub-Zero123/mcdk-assistant).

It starts in milliseconds and keeps its index in compressed files, so each question gets a process
of its own: nothing to supervise, and no memory in use between questions."""

from __future__ import annotations

import asyncio
import contextlib
import json
from pathlib import Path

from .nlk import Refused

TIMEOUT = 30
_running = asyncio.Semaphore(2)


async def ask(program: Path, tool: str, command: str) -> str:
    start = {"protocolVersion": "2025-03-26", "capabilities": {}, "clientInfo": {"name": "netherlink", "version": "1"}}
    messages = [
        {"id": 1, "method": "initialize", "params": start},
        {"method": "notifications/initialized"},
        {"id": 2, "method": "tools/call", "params": {"name": tool, "arguments": {"command": command}}},
    ]
    request = "".join(json.dumps({"jsonrpc": "2.0"} | message) + "\n" for message in messages)
    async with _running:
        process = await asyncio.create_subprocess_exec(
            program, "--stdio", cwd="/", env={},
            stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.DEVNULL,
        )  # fmt: skip
        try:
            output, _ = await asyncio.wait_for(process.communicate(request.encode()), TIMEOUT)
        except TimeoutError:
            raise Refused("查询超时，请换更具体的关键词") from None
        finally:
            if process.returncode is None:
                with contextlib.suppress(ProcessLookupError):
                    process.kill()
                await process.wait()
    for line in output.splitlines():
        with contextlib.suppress(ValueError):
            reply = json.loads(line)
            if reply.get("id") == 2:
                return _text(reply)
    raise Refused("资料库没有返回结果")


def _text(reply: dict) -> str:
    result = reply.get("result", {})
    text = "\n\n".join(item["text"] for item in result.get("content", []) if item.get("type") == "text")
    if "error" in reply or result.get("isError"):
        raise Refused(text or reply.get("error", {}).get("message", "查询失败"))
    return text or "没有找到。换个关键词或分区再试；help 列出全部分区。"
