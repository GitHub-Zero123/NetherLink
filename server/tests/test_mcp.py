import io
import json
import zipfile

import httpx
from conftest import TOKEN

READ = {"status", "logs", "screenshot", "observe", "ui_tree", "ui_find", "ui_wait", "world_list", "job"}
CONTROL = {"launch", "stop", "reload", "ui_click", "game_input"}


def data(result):
    assert not result.is_error, result.content
    return json.loads(result.content[0].text)


def names(server, use_tools):
    async def body(client):
        return {tool.name for tool in (await client.list_tools()).tools}

    return use_tools(server, body)


def test_token_is_required(start):
    server = start()
    request = {"jsonrpc": "2.0", "id": 1, "method": "tools/list"}
    for headers in ({}, {"Authorization": "Bearer x"}, {"Authorization": f"Bearer {TOKEN}x"}, {"Authorization": TOKEN}):
        reply = httpx.post(server.mcp + "/mcp", json=request, headers=headers)
        assert reply.status_code == 401 and reply.headers["www-authenticate"] == "Bearer"
    # The console's port does not serve MCP, nor the other way round.
    assert httpx.get(server.mcp + "/", headers={"Authorization": f"Bearer {TOKEN}"}).status_code == 404


def test_groups_decide_which_tools_exist(start, use_tools):
    server = start()
    assert names(server, use_tools) == READ | CONTROL
    assert server.ctl("mcp", "allow", "read").returncode == 0  # without a restart
    assert names(server, use_tools) == READ
    assert server.ctl("mcp", "allow", "read,everything").returncode == 1
    assert server.ctl("mcp", "allow", "read,control,exec,sync,worlds").returncode == 0
    assert names(server, use_tools) - READ - CONTROL == {
        "run_python", "run_test", "mod_list", "mod_upload_url", "mod_write", "mod_remove", "sync_mod",
        "world_create", "world_delete",
    }  # fmt: skip


def test_new_token_replaces_the_old_one(start, use_tools):
    server = start()
    token = server.ctl("mcp", "token").stdout.split()[2]
    reply = httpx.post(server.mcp + "/mcp", json={}, headers={"Authorization": f"Bearer {TOKEN}"})
    assert reply.status_code == 401

    async def body(client):
        return data(await client.call_tool("status", {}))

    assert use_tools(server, body, token)["ok"]


def test_looking_and_clicking(start, use_tools):
    server = start()

    async def body(client):
        assert data(await client.call_tool("status", {}))["data"]["game"]["phase"] == "in_world"
        assert data(await client.call_tool("logs", {"since": 38}))["data"]["next"] == 40
        shot = await client.call_tool("screenshot", {})
        assert [item.type for item in shot.content] == ["text", "image"]
        clicked = await client.call_tool("ui_click", {"caption": "--商店"})
        assert clicked.content[1].type == "image"
        assert (await client.call_tool("ui_click", {})).is_error
        assert (await client.call_tool("launch", {"restart_with_new_data": True})).is_error
        assert (await client.call_tool("run_python", {"code": "1"})).is_error

    use_tools(server, body)
    calls = server.calls()
    assert {call["actor"] for call in calls} == {"MCP"}
    assert calls[-1]["args"][:4] == ["ui", "--json", "click", "--text"]


def test_long_operations_become_jobs(start, use_tools, monkeypatch):
    import asyncio

    from netherlink_server import tools

    monkeypatch.setattr(tools, "INLINE_SECONDS", 0.05)

    async def body():
        jobs = tools.Jobs()
        first = await jobs.run(asyncio.sleep(0.2, "done"))
        assert first["state"] == "running"
        await asyncio.sleep(0.3)
        return await jobs.wait(first["job"])

    assert asyncio.run(body()) == "done"

    async def slow(client):
        assert data(await client.call_tool("launch", {"world": "slow"}))["ok"]

    use_tools(start(), slow)


def test_an_agent_never_sees_the_pairing_code(start, use_tools):
    server = start()
    (server.home / "unpaired").touch()

    async def body(client):
        for name, arguments in (("status", {}), ("launch", {}), ("screenshot", {})):
            result = await client.call_tool(name, arguments)
            assert "123456" not in result.content[0].text and "abcdef" not in result.content[0].text
            assert json.loads(result.content[0].text)["error"]["needs_user_action"]

    use_tools(server, body)


def pack(files: dict[str, str]) -> bytes:
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, content in files.items():
            archive.writestr(name, content)
    return out.getvalue()


def test_push_and_sync(start, use_tools):
    server = start(allow="read,sync")
    local = lambda url: url.replace("https://nlk.example", server.mcp)

    async def body(client):
        async def call(name, **arguments):
            result = await client.call_tool(name, arguments)
            return result, result.content[0].text

        _, url = await call("mod_upload_url", mod="demo")
        content = pack({"bp/manifest.json": "one", "rp/a.txt": "a"})
        async with httpx.AsyncClient() as http:
            assert (await http.get(local(url))).status_code == 405
            assert (await http.put(local(url), content=content)).json()["files"] == 2
            assert (await http.put(local(url), content=content)).status_code == 404  # only once
            assert (await http.put(server.mcp + "/upload/x", content=content)).status_code == 404

        await call("mod_write", mod="demo", files={"bp/manifest.json": "二", "bp/new/b.py": "b"}, delete=["rp"])
        demo = server.mods / "demo"
        assert (demo / "bp/manifest.json").read_text() == "二" and (demo / "bp/new/b.py").exists()
        assert not (demo / "rp").exists()

        preview = data(await client.call_tool("sync_mod", {"mod": "demo", "world": "w", "paths": ["bp"]}))
        assert preview["data"]["dry_run"] is True and preview["data"]["dirs"] == [str(demo / "bp")]
        applied = data(await client.call_tool("sync_mod", {"mod": "demo", "world": "w", "apply": True}))
        assert applied["data"]["dry_run"] is False

        for path in ("../x", "/etc/x", "a/../../x", "a//b", "", "a\\b", "bp"):
            assert (await call("mod_write", mod="demo", files={path: "x"}))[0].is_error, path
        for mod in ("..", ".hidden", "a/b", ""):
            assert (await call("mod_write", mod=mod, files={"a": "x"}))[0].is_error, mod
        for wrong in ({"mod": "other"}, {"mod": "demo", "paths": [".."]}, {"mod": "demo", "paths": ["rp"]}):
            assert (await client.call_tool("sync_mod", {"world": "w", **wrong})).is_error, wrong

        await call("mod_remove", mod="demo")
        assert "demo" not in (await call("mod_list"))[1]

    use_tools(server, body)


def test_bad_archives_change_nothing(start, use_tools):
    server = start(allow="sync", UPLOAD_LIMIT_MB="1")
    link = zipfile.ZipInfo("bp/link")
    link.external_attr = 0o120777 << 16
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w") as archive:
        archive.writestr(link, "/etc/passwd")
    bad = [b"no zip", pack({"../escape": "x"}), pack({"/abs": "x"}), pack({"a": "x", "a/b": "y"}), pack({"big": "0" * 2_000_000})]

    async def body(client):
        async def push(content):
            url = (await client.call_tool("mod_upload_url", {"mod": "shop"})).content[0].text
            async with httpx.AsyncClient() as http:
                return await http.put(url.replace("https://nlk.example", server.mcp), content=content)

        for content in bad:
            assert (await push(content)).status_code == 400
            assert (server.mods / "shop" / ".mcdev.json").exists()
        assert (await push(out.getvalue())).status_code == 200
        assert not (server.mods / "shop" / "bp" / "link").is_symlink()

    use_tools(server, body)
    assert [item.name for item in server.mods.iterdir()] == ["shop"]
