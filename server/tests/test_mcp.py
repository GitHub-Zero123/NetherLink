import json

import httpx
from conftest import HERE, TOKEN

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
        assert reply.status_code == 401 and reply.headers["www-authenticate"].startswith("Bearer resource_metadata=")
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
        "run_python", "run_test", "mod_push_url", "mod_write", "mod_files",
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


def test_documentation(start, use_tools):
    server = start(allow="read", DOCS_BIN=str(HERE / "fake_mcdk.py"))
    assert names(server, use_tools) == READ | {"minecraft_docs", "minecraft_sapi"}

    async def body(client):
        async def ask(tool, command):
            result = await client.call_tool(tool, {"command": command})
            return result.is_error, result.content[0].text

        assert await ask("minecraft_docs", 'event "破坏\n方块"') == (False, 'minecraft_docs: event "破坏\n方块"')
        assert await ask("minecraft_sapi", "symbol Player") == (False, "minecraft_sapi: symbol Player")
        failed, text = await ask("minecraft_docs", "api nothing")
        assert not failed and "没有找到" in text
        failed, text = await ask("minecraft_docs", "read missing")
        assert failed and "file not found: missing" in text

    use_tools(server, body)
