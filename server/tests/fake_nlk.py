#!/usr/bin/env python3
"""Stands in for nlk: a daemon with the control protocol and one phone that is in a world.

The phone keeps synced files in $NLK_HOME/phone/<type>/<uuid> and enabled packs in phone/active.json.
Appends every command line to $NLK_HOME/calls.jsonl. With $NLK_HOME/unpaired there is no phone.
"""
import json
import os
import socketserver
import struct
import sys
import threading
import time
import zlib
from pathlib import Path

HOME = Path(os.environ["NLK_HOME"])
HERE = Path(__file__).parent
GAME = {"phase": "in_world", "session": 3, "world_id": "netherlink_test", "world_epoch": 1}
PHONE = {"id": "phone-1", "name": "测试手机", "online": True, "game": GAME}
PAIRING = {
    "code": "123456", "address": "172.18.0.2:47100", "addresses": ["172.18.0.2", "10.0.2.2"], "pairing_id": 1,
    "uri": "netherlink://pair?v=1&ep=nl%2Btcp://172.18.0.2:47100&ep=nl%2Btcp://10.0.2.2:47100&ot=abcdef",
}  # fmt: skip


def paired() -> bool:
    return not (HOME / "unpaired").exists()


# ---- daemon ----


class State:
    changed = threading.Condition()
    events: list = []
    revision = 1


def fnv(content: bytes) -> str:
    state = 0xCBF29CE484222325
    for byte in content:
        state = ((state ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return f"{state:016x}"


def phone(method: str, params: dict) -> dict:
    root, active = HOME / "phone", HOME / "phone" / "active.json"
    root.mkdir(exist_ok=True)
    enabled = json.loads(active.read_text()) if active.exists() else {}
    if method == "device.state":
        return {"state": {"game": GAME}}
    if method == "device.upload":
        with (HOME / "batches").open("a") as out:
            out.write(f"{len(params['files'])}\n")
        for file in params["files"]:
            content = Path(file["local"]).read_bytes()
            assert (len(content), fnv(content)) == (file["size"], file["hash"])
            target = root / file["type"] / file["name"] / file["path"]
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(content)
        return {}
    method, params = params["method"], params["params"]
    if method == "sync.manifest":
        packs = []
        for pack in params["packs"]:
            folder = root / pack["type"] / pack["name"]
            files = [
                {"path": str(path.relative_to(folder)), "size": path.stat().st_size, "hash": fnv(path.read_bytes())}
                for path in sorted(folder.rglob("*"))
                if path.is_file()
            ]
            packs.append({**pack, "exists": folder.is_dir(), "files": files})
        reply = {"packs": packs, "active": enabled.get(params["world"], {})}
        # Two pages, as for a pack with many files.
        if packs and len(packs[0]["files"]) > 1:
            if "cursor" not in params:
                packs[0]["files"] = packs[0]["files"][:1]
                return {**reply, "packs": packs[:1], "next": {"pack": 0}}
            packs[0]["files"] = packs[0]["files"][1:]
        return reply
    if method == "sync.delete":
        for path in params["paths"]:
            (root / params["type"] / params["name"] / path).unlink()
    if method == "sync.commit":
        enabled[params.pop("world")] = params
        active.write_text(json.dumps(enabled))
    return {}


class Control(socketserver.StreamRequestHandler):
    def handle(self) -> None:
        size = struct.unpack(">I", self.rfile.read(4))[0]
        request = json.loads(self.rfile.read(size))
        method, params, result = request["method"], request["params"], {}
        if request["token"] != "fake-token":
            return
        with State.changed:
            if method == "activity.record":
                State.revision += 1
                State.events.append({**params, "seq": State.revision, "time": int(time.time() * 1000)})
                State.changed.notify_all()
            elif method == "activity.wait":
                State.changed.wait_for(lambda: State.revision != params["after"], 600)
                events = [event for event in State.events if event["seq"] > params["after"]]
                devices = [PHONE] if paired() else []
                result = {"cursor": State.revision, "devices": devices, "events": events, "gap": False}
        reply = {"ok": True, "result": result}
        if method.startswith("device."):
            if paired():
                reply["result"] = phone(method, params)
            else:
                reply = {"ok": False, "error": {"code": "device_offline", "message": "The phone is not connected"}}
        body = json.dumps(reply).encode()
        self.wfile.write(struct.pack(">I", len(body)) + body)
        if method == "daemon.stop":
            threading.Thread(target=self.server.shutdown).start()


class ControlServer(socketserver.ThreadingTCPServer):
    daemon_threads = True


def daemon() -> None:
    with ControlServer(("127.0.0.1", 0), Control) as server:
        info = {"port": server.server_address[1], "token": "fake-token", "pid": os.getpid(), "activity": True}
        (HOME / "daemon.json").write_text(json.dumps(info))
        server.serve_forever(0.05)
    (HOME / "daemon.json").unlink()


def call(method: str, params: dict) -> None:
    import socket

    info = json.loads((HOME / "daemon.json").read_text())
    with socket.create_connection(("127.0.0.1", info["port"])) as link:
        body = json.dumps({"token": info["token"], "method": method, "params": params}).encode()
        link.sendall(struct.pack(">I", len(body)) + body)
        link.recv(4)


# ---- commands ----


def picture(width: int = 320, height: int = 180) -> bytes:
    rows = b"".join(
        b"\0" + b"".join(bytes((60, 120 + y // 3, 200 - x // 3)) if y < 110 else bytes((70, 140, 60)) for x in range(width))
        for y in range(height)
    )
    chunk = lambda kind, data: struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")


def shot() -> dict:
    path = Path.cwd() / "shot.png"
    path.write_bytes(picture())
    return {"path": str(path), "width": 320, "height": 180}


CONTROLS = [
    {"path": "/main/hud", "type": "Panel", "box": [0, 0, 640, 360], "center": [320, 180]},
    {"path": "/main/hud/shop", "type": "Button", "text": "商店", "box": [520, 20, 100, 40], "center": [570, 40]},
    {"path": "/main/hud/coins", "type": "Label", "text": "1280", "box": [20, 20, 90, 30], "center": [65, 35]},
]
LINES = [
    ("INFO", "client", "[ShopMod] 打开商店界面"),
    ("INFO", "server", "[ShopMod] Loaded 24 goods from config/shop.json"),
    ("WARN", "server", "[Inventory] Item not found: shop:golden_key"),
    ("ERROR", "server", "[Inventory] AssertionError: Expected 1, got 0"),
]
WORLDS = [
    {"id": "netherlink_test", "name": "NetherLink", "type": "flat", "game_mode": "creative", "configured": True,
     "created": True, "in_use": True, "size_bytes": 48234496, "last_played": 1797900000000},
    {"id": "shop_dev", "name": "商店联调", "type": "infinite", "game_mode": "survival", "configured": True,
     "created": True, "size_bytes": 1288490188, "last_played": 1797000000000},
]  # fmt: skip


def answer(command: str, args: list[str]) -> dict:
    if command == "logs":
        since = int(args[args.index("--since") + 1]) if "--since" in args else 0
        lines = [
            {"seq": i, "t": 1797900000000 + i * 1000, "level": level, "side": side, "text": message}
            for i, (level, side, message) in enumerate(LINES * 10, 1)
            if i > since
        ]
        return {"lines": lines, "next": 40, "last_seq": 40, "dropped": 0}
    if command == "ui":
        data = {"screen": "hud.hud_screen", "canvas": [640, 360], "controls": CONTROLS, "count": 3, "next": None}
        return data | ({"shot": shot()} if "--shot" in args else {})
    if command == "world":
        return {"action": args[0], "default_world": "netherlink_test", "worlds": WORLDS}
    if command == "profile":
        if "start" in args:
            return {"started": True}
        row = {"name": "on_tick", "file": "shop/server.py", "line": 12, "side": "client", "calls": 600, "own_ms": 42.5,
               "total_ms": 80.0, "mod": True, "callers": []}  # fmt: skip
        return {"rows": [row], "mods": ["shop"], "sides": {"client": {"seconds": 10, "frames": 600}}}
    if command == "launch" and "slow" in args:
        time.sleep(3)
    return {
        "devices": {"devices": [PHONE]},
        "status": {"devices": [PHONE], "game": GAME},
        "shot": shot() if command == "shot" else {},
        "fps": {"fps": 57.5},
        "exec": {"value": "42", "stdout": "", "exception": None},
    }.get(command, {})


def main() -> int:
    command, args = sys.argv[1], sys.argv[2:]
    if command == "schema":
        print((HERE / "schema.json").read_text())
        return 0
    if command == "daemon":
        daemon() if args == ["run"] else call("daemon.stop", {})
        return 0
    actor = os.environ.get("NLK_ACTOR", "CLI")
    with (HOME / "calls.jsonl").open("a") as calls:
        calls.write(json.dumps({"actor": actor, "args": sys.argv[1:], "environment": sorted(os.environ)}) + "\n")
    if command == "pair" or (not paired() and command != "devices"):
        message = f"Pairing code 123456 at {PAIRING['address']}"
        error = {"code": "needs_user_action", "message": message, "user_steps": [f"填写地址 {PAIRING['address']}"]}
        print(json.dumps({"ok": False, "command": command, "data": PAIRING, "error": error}))
        return 10
    begun = time.time()
    data = answer(command, [arg for arg in args if arg != "--json"])
    if command not in ("logs", "devices", "fps"):
        event = {"id": os.urandom(12).hex(), "command": command, "actor": actor, "device": "phone-1"}
        call("activity.record", {**event, "exit": 0, "ms": int((time.time() - begun) * 1000)})
    print(json.dumps({"ok": True, "command": command, "data": data}, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
