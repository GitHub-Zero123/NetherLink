import json
import subprocess
import threading
import time

import httpx
from conftest import PASSWORD


def browser(server) -> httpx.Client:
    return httpx.Client(base_url=server.console, headers={"Origin": server.console}, timeout=40)


def sign_in(client: httpx.Client, password: str = PASSWORD, username: str = "owner") -> httpx.Response:
    return client.post("/api/login", json={"username": username, "password": password})


def run(client: httpx.Client, *args: str) -> httpx.Response:
    return client.post("/api/run", json={"args": args, "device": ""})


def test_nothing_without_signing_in(start):
    server = start()
    with browser(server) as client:
        page = client.get("/")
        assert page.text == "<login.html>"
        assert "frame-ancestors 'none'" in page.headers["content-security-policy"]
        assert client.get("/style.css").status_code == 200
        assert client.get("/index.html").status_code == 404
        for path in ("/app.js", "/api/workspace", "/api/activity", "/api/browse", "/api/project?path=/etc/passwd"):
            assert client.get(path).status_code == 401, path
        assert run(client, "status").status_code == 401
        assert client.put("/api/workspace", content="{}").status_code == 401
    assert server.calls() == []


def test_sign_in_and_out(start):
    server = start()
    with browser(server) as client:
        assert sign_in(client, username="admin").status_code == 401
        reply = sign_in(client)
        assert reply.status_code == 200
        cookie = reply.headers["set-cookie"].lower()
        assert "httponly" in cookie and "samesite=strict" in cookie
        assert client.get("/").text == "<index.html>"
        assert run(client, "status").json()["code"] == 0
        old = dict(client.cookies)
        assert client.post("/api/logout", json={}).status_code == 200
        assert httpx.get(server.console + "/api/workspace", cookies=old).status_code == 401


def test_cookie_is_https_only_by_default(start):
    server = start(CONSOLE_INSECURE="")
    with browser(server) as client:
        cookie = sign_in(client).headers["set-cookie"]
        assert cookie.startswith("__Host-nlk=") and "Secure" in cookie


def test_guessing_is_slowed_down(start):
    server = start()
    with browser(server) as client:
        assert [sign_in(client, "wrong").status_code for _ in range(6)] == [401] * 5 + [429]
        assert sign_in(client).status_code == 429  # not even with the right one


def test_other_sites_are_refused(start):
    server = start()
    with browser(server) as client:
        sign_in(client)
        for origin in ("https://evil.example", "null", ""):
            reply = client.post("/api/run", json={"args": ["stop"]}, headers={"Origin": origin})
            assert reply.status_code == 403
    assert server.calls() == []


def test_commands_are_limited(start):
    server = start()
    mod = str(server.mods / "shop")
    (server.mods / "out").symlink_to("/etc")
    refused = [
        ["daemon", "stop"], ["usb", "on"], ["call", "agent.status"], ["exec", "-f", "/etc/passwd"], ["exec", "-"],
        ["exec", "--file=/etc/passwd"], ["test", "/etc/passwd"], ["act", "--file", "/etc/passwd"],
        ["shot", "-o", "/tmp/x"], ["shot", "--output=/tmp/x"], ["launch", "--config", "/etc/passwd"],
        ["sync"], ["sync", "/etc"], ["sync", mod + "/../../.."], ["sync", "relative"], ["sync", mod, "--project", "/"],
        ["sync", str(server.mods / "out")], ["sync", "--", "/etc"], ["pair", "--usb"], ["--json", "daemon"], [],
    ]  # fmt: skip
    with browser(server) as client:
        sign_in(client)
        for args in refused:
            assert run(client, *args).status_code == 400, args
        assert server.calls() == []
        # A value that looks like an option is still a value.
        assert run(client, "exec", "--side", "client", "-c", "--file").status_code == 200
        assert run(client, "sync", mod, "--world", "w", "--dry-run").json()["payload"]["data"]["dirs"] == [mod]
    calls = server.calls()
    assert [call["actor"] for call in calls] == ["WEB", "WEB"]
    assert "PUBLIC_URL" not in calls[0]["environment"]


def test_screenshot_and_pairing_address(start):
    server = start()
    with browser(server) as client:
        sign_in(client)
        shot = run(client, "shot").json()
        assert shot["image"]["type"] == "image/png" and shot["payload"]["data"]["path"] == "shot.png"
        pairing = run(client, "pair")
        assert pairing.json()["code"] == 10
        data = pairing.json()["payload"]["data"]
        assert data["address"] == "100.64.0.9:47100"
        assert data["uri"] == "netherlink://pair?v=1&ep=nl%2Btcp://100.64.0.9:47100&ot=abcdef"
        assert "172.18" not in pairing.text


def test_project_file_versions(start):
    server = start()
    with browser(server) as client:
        sign_in(client)
        first = client.get("/api/workspace")
        assert first.text == ""
        saved = client.put("/api/workspace", content='{"version":1}', headers={"If-Match": first.headers["etag"]})
        assert saved.status_code == 200
        assert client.put("/api/workspace", content="{}", headers={"If-Match": first.headers["etag"]}).status_code == 412
        assert client.put("/api/workspace", content="no", headers={"If-Match": saved.json()["version"]}).status_code == 400
        again = client.get("/api/workspace")
        assert again.text == '{"version":1}' and again.headers["etag"] == saved.json()["version"]


def test_folders_stay_inside_the_roots(start):
    server = start()
    (server.mods / "out").symlink_to("/etc")
    with browser(server) as client:
        sign_in(client)
        get = lambda path: client.get("/api/browse", params={"path": str(path)})
        assert [folder["name"] for folder in get("").json()["folders"]] == ["out", "shop"]
        shop = get(server.mods / "shop").json()
        assert [folder["name"] for folder in shop["folders"]] == ["behavior"]
        assert [file["name"] for file in shop["files"]] == [".mcdev.json"]
        for path in ("/etc", server.home, server.mods / "..", server.mods / "out", server.mods / "missing"):
            assert get(path).status_code == 400, path
        project = lambda path: client.get("/api/project", params={"path": str(path)})
        assert project(server.mods / "shop" / ".mcdev.json").text == "{}"
        assert project(server.home / "daemon.json").status_code == 400


def test_activity_reaches_every_tab(start):
    server = start()
    with browser(server) as client:
        sign_in(client)
        now = client.get("/api/activity?after=0").json()
        assert now["devices"][0]["id"] == "phone-1"
        answers = []
        wait = lambda: answers.append(client.get(f"/api/activity?after={now['cursor']}").json())
        tabs = [threading.Thread(target=wait) for _ in range(20)]
        for tab in tabs:
            tab.start()
        time.sleep(0.5)
        assert not answers
        run(client, "observe")
        for tab in tabs:
            tab.join(10)
        assert len(answers) == 20
        assert {answer["events"][0]["command"] for answer in answers} == {"observe"}


def test_stops_cleanly_and_restarts_the_daemon(start):
    server = start()
    info = server.home / "daemon.json"
    before = info.read_text()
    subprocess.run(["kill", "-9", str(json.loads(before)["pid"])], check=True)
    deadline = time.time() + 10
    while info.read_text() == before and time.time() < deadline:
        time.sleep(0.1)
    assert info.read_text() != before
    time.sleep(0.5)
    assert server.stop() == 0
    assert not info.exists()


def test_nlkctl_shows_and_changes_the_login(start):
    server = start()
    shown = server.ctl("show").stdout
    for part in ("https://nlk.example/mcp", "Authorization: Bearer tttt", "owner", PASSWORD, "100.64.0.9:47100"):
        assert part in shown, part
    with browser(server) as client:
        sign_in(client)
        assert client.get("/api/workspace").status_code == 200
        password = server.ctl("console", "password").stdout.split()[-1]
        assert client.get("/api/workspace").status_code == 401  # signed out at once
        assert sign_in(client).status_code == 401
        assert server.ctl("console", "user", "小明").returncode == 0
        assert sign_in(client, password, "小明").status_code == 200
    assert server.ctl("console", "password", "short").returncode == 1
    assert server.ctl("nonsense").returncode == 2
    assert (server.home / "server.json").stat().st_mode & 0o777 == 0o600


def test_joining_tailscale_from_the_console(start, tmp_path):
    import os
    from pathlib import Path

    socket = tmp_path / "tailscaled.sock"
    path = f"{Path(__file__).parent}:{os.environ['PATH']}"
    server = start(TAILSCALE_SOCKET=str(socket), PATH=path, PUBLIC_ADDR="", PUBLIC_URL="")
    with browser(server) as client:
        assert client.get("/api/tailscale").status_code == 401
        assert client.post("/api/tailscale", json={"action": "connect"}).status_code == 401
        sign_in(client)
        change = lambda action: client.post("/api/tailscale", json={"action": action})
        assert client.get("/api/tailscale").json()["state"] == "NeedsLogin"
        assert change("connect").json()["login"] == "https://login.tailscale.com/a/abc"
        assert "https://login.tailscale.com/a/abc" in server.ctl("show").stdout
        assert change("_run").status_code == 400

        socket.write_text('{"BackendState": "Running"}')  # the owner signed in
        deadline = time.time() + 15
        while not (now := client.get("/api/tailscale").json())["enable"] and time.time() < deadline:
            time.sleep(0.2)
        assert now["phone"] == "100.64.0.7:47100" and now["mcp"] == "https://nlk.tail1.ts.net/mcp"
        assert now["enable"] == "https://login.tailscale.com/f/funnel?node=n1"
        assert run(client, "pair").json()["payload"]["data"]["address"] == "100.64.0.7:47100"
        assert change("disconnect").json()["state"] == "NeedsLogin"
