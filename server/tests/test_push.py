import asyncio
import io
import json
import subprocess
import tarfile

import httpx
import pytest

BP, RP = "3a1f0c52-8d4e-4b9a-a1c3-5e7f9b2d4c61", "5C3F2E74-AF60-4DBC-83E5-7A9B1D4F6E83"
bp, rp = (uuid.replace("-", "").lower() for uuid in (BP, RP))


def manifest(uuid: str, kind: str) -> str:
    return '{"header": {"name": "http://x", "uuid": "%s"}, /* a */ "modules": [{"type": "%s"}]} // b' % (uuid, kind)


MOD = {
    # The scripts come before their manifest, as in a real archive.
    "BP/aScripts/__init__.py": "",
    "BP/aScripts/main.py": "x = 1\n",
    "BP/entities/a.json": "{}",
    "BP/manifest.json": manifest(BP, "data"),
    "RP/manifest.json": manifest(RP, "resources"),
    "RP/textures/a.png": "p" * 200_000,
    "BP/aScripts/main.pyc": "junk",
    "BP/.git/HEAD": "junk",
    "README.md": "not in a pack",
}


def pack(files: dict[str, str], mode: str = "w:gz") -> bytes:
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode=mode) as archive:
        for name, content in files.items():
            entry = tarfile.TarInfo(name)
            entry.size = len(content.encode())
            archive.addfile(entry, io.BytesIO(content.encode()))
    return out.getvalue()


class Agent:
    def __init__(self, server, client):
        self.server, self.client = server, client
        self.http = httpx.AsyncClient(timeout=30)

    async def call(self, name, **arguments):
        result = await self.client.call_tool(name, arguments)
        text = result.content[0].text
        return "Error: " + text if result.is_error else text if text.startswith("http") else json.loads(text)

    async def address(self, **arguments):
        return await self.call("mod_push_url", **{"world": "netherlink_test", **arguments})

    async def put(self, url, content):
        reply = await self.http.put(url.replace("https://nlk.example", self.server.mcp), content=content)
        return reply.status_code, reply.json()

    async def push(self, files, **arguments):
        content = pack(files)
        code, preview = await self.put(await self.address(**arguments), content)
        assert code == 200, preview
        code, applied = await self.put(preview["apply"], content)
        assert code == 200, applied
        return preview, applied


@pytest.fixture
def agent(start, use_tools):
    def run(body, **env):
        server = start(allow="read,sync", **env)

        async def session(client):
            return await body(Agent(server, client))

        use_tools(server, session)
        assert not [path for path in server.temporary.rglob("*") if path.is_file()]  # nothing stays here
        return server

    return run


def on_phone(server) -> set[str]:
    root = server.home / "phone"
    return {str(path.relative_to(root)) for path in root.rglob("*") if path.is_file()} - {"active.json"}


def test_streaming_a_mod(agent):
    async def body(agent):
        server = agent.server
        content = pack(MOD)
        url = await agent.address()
        code, preview = await agent.put(url, content)
        assert code == 200 and preview["preview"] and preview["upload_files"] == 6 and preview["reload"] == "addons"
        assert on_phone(server) == set()  # a preview changes nothing
        assert (await agent.put(url, content))[0] == 404  # only once
        code, applied = await agent.put(preview["apply"], content)
        assert code == 200 and applied["applied"] and applied["reload"]["ok"], applied
        assert (await agent.put(preview["apply"], content))[0] == 404
        assert on_phone(server) == {
            f"behavior/{bp}/{name}" for name in ("aScripts/__init__.py", "aScripts/main.py", "entities/a.json", "manifest.json")
        } | {f"resource/{rp}/manifest.json", f"resource/{rp}/textures/a.png"}
        assert await agent.call("mod_files", world="netherlink_test") == {
            "world": "netherlink_test", "active": {"behavior_packs": [bp], "resource_packs": [rp]},
        }  # fmt: skip

        # Only what changed goes on, and Python alone is reloaded in place.
        preview, applied = await agent.push(MOD | {"BP/aScripts/main.py": "x = 2\n"})
        assert preview["packs"][0]["upload"] == ["aScripts/main.py"] and preview["upload_files"] == 1
        assert applied["reload"]["kind"] == "python"
        assert server.calls()[-1]["args"][-3:] == ["python", "--module", "aScripts.main"]
        assert (await agent.push(MOD | {"BP/aScripts/main.py": "x = 2\n"}))[1]["reload"] == {"kind": "none"}

        # Leaving something out removes it, and a pack that is not in the tar is switched off.
        less = {"BP/manifest.json": MOD["BP/manifest.json"], "BP/aScripts/main.py": "x = 2\n"}
        preview, _ = await agent.push(less, world="other")
        assert preview["packs"][0]["remove"] == ["aScripts/__init__.py", "entities/a.json"]
        preview, _ = await agent.push(less, paths=["BP"])
        assert preview["removed_packs"] == [{"type": "resource", "name": rp}]

    agent(body)


def test_curl_and_tar(agent, tmp_path):
    async def body(agent):
        for name, content in MOD.items():
            (tmp_path / "repo" / name).parent.mkdir(parents=True, exist_ok=True)
            (tmp_path / "repo" / name).write_text(content)
        url = await agent.address()
        for _ in range(2):
            command = f"tar -cz . | curl -sST - {url.replace('https://nlk.example', agent.server.mcp)}"
            done = await asyncio.to_thread(
                subprocess.run, command, shell=True, cwd=tmp_path / "repo", capture_output=True, text=True, timeout=30
            )
            reply = json.loads(done.stdout)
            url = reply.get("apply", "")
        assert reply["applied"]

    agent(body)


def test_large_mods_pass_in_batches(agent):
    async def body(agent):
        files = {f"textures/{i}": str(i) * 1000 for i in range(1200)} | {"manifest.json": manifest(RP, "resources")}
        assert (await agent.push(files))[0]["upload_files"] == 1201
        batches = [int(line) for line in (agent.server.home / "batches").read_text().split()]
        assert batches == [500, 500, 201]

    agent(body)


def test_second_pass_must_match(agent):
    async def body(agent):
        async def second(files):
            _, preview = await agent.put(await agent.address(), pack(MOD))
            return await agent.put(preview["apply"], pack(files))

        code, reply = await second(MOD | {"BP/aScripts/main.py": "y = 1\n"})
        assert code == 400 and "预览" in reply["error"]
        code, reply = await second({name: text for name, text in MOD.items() if not name.endswith("a.png")})
        assert code == 400 and "a.png" in reply["error"]
        assert (await agent.call("mod_files", world="netherlink_test"))["active"] == {}  # never enabled

        # The phone changed between the two passes.
        _, preview = await agent.put(await agent.address(), pack(MOD))
        await agent.push(MOD)
        code, reply = await agent.put(preview["apply"], pack(MOD))
        assert code == 400 and "重新" in reply["error"]

    agent(body)


def test_bad_input_changes_nothing(agent):
    link = io.BytesIO()
    with tarfile.open(fileobj=link, mode="w") as archive:
        entry = tarfile.TarInfo("BP/link")
        entry.type, entry.linkname = tarfile.SYMTYPE, "/etc/passwd"
        archive.addfile(entry)
    one = {"manifest.json": MOD["BP/manifest.json"]}
    bad = [
        b"", b"no tar", pack(MOD)[:-5000], pack(MOD)[:300], link.getvalue(), pack({"../escape": "x"} | one), pack({"/abs": "x"} | one),
        pack({"a": "x"}), pack({"manifest.json": "{}"}), pack(one | {"big": "0" * 2_000_000}), pack({"deep/er/manifest.json": "{}"}),
        pack({"a/manifest.json": MOD["BP/manifest.json"], "b/manifest.json": MOD["BP/manifest.json"]}),
    ]  # fmt: skip

    async def body(agent):
        for content in bad:
            code, reply = await agent.put(await agent.address(), content)
            assert code == 400 and reply["error"], (content[:40], reply)
        assert "deep/er" in (await agent.put(await agent.address(), bad[-2]))[1]["error"]
        assert (await agent.put(agent.server.mcp + "/push/x", b""))[0] == 404
        assert (await agent.http.get(agent.server.mcp + "/push/x")).status_code == 405
        url = await agent.address()
        assert agent.server.ctl("mcp", "allow", "read").returncode == 0
        assert (await agent.put(url, pack(MOD)))[0] == 403  # the owner has switched it off since

    assert on_phone(agent(body, MAX_FILE_MB="1")) == set()


def test_single_files(agent):
    async def body(agent):
        async def write(**arguments):
            return await agent.call("mod_write", **{"world": "netherlink_test", "pack": BP, **arguments})

        assert "没有这个包" in await write(files={"a.py": "1"})
        await agent.push(MOD)
        done = await write(files={"aScripts/main.py": "x = 3\n", "entities/a.json": "{}"})
        assert (done["written"], done["unchanged"], done["reload"]["kind"]) == (["aScripts/main.py"], 1, "python")
        done = await write(files={"b.txt": "Yg=="}, encoding="base64", delete=["entities/a.json", "missing"], reload="none")
        assert done["deleted"] == ["entities/a.json"] and done["reload"] == {"kind": "none"}
        listing = await agent.call("mod_files", world="netherlink_test", pack=BP)
        assert listing["type"] == "behavior" and listing["files"]["b.txt"] == 1 and "entities/a.json" not in listing["files"]

        # A new pack joins those that are enabled.
        third = "00000000-0000-0000-0000-000000000003"
        done = await write(pack=third, files={"manifest.json": manifest(third, "data")})
        assert done["reload"]["kind"] == "addons"
        active = (await agent.call("mod_files", world="netherlink_test"))["active"]
        assert active == {"behavior_packs": [bp, third.replace("-", "")], "resource_packs": [rp]}

        for path in ("../x", "/etc/x", "a//b", "", "a\\b", ".hidden", "x.pyc"):
            assert "Error" in await write(files={path: "x"}), path
        assert "Error" in await write(files={"manifest.json": manifest(RP, "data")})
        assert "Error" in await write(delete=["manifest.json"])
        assert "Error" in await write(pack="..", files={"a": "x"})

    agent(body)


def test_without_a_phone(agent):
    async def body(agent):
        (agent.server.home / "unpaired").touch()
        assert "手机没有连接" in await agent.address()

    agent(body)
