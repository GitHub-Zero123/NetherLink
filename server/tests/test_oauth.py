import base64
import hashlib
import json
import re
import subprocess
import sys
import time
from urllib.parse import parse_qs, urlsplit

import httpx
import pytest
from conftest import PASSWORD, TOKEN

from netherlink_server.grants import Grants

BASE = "https://nlk.example"
CALLBACK = "https://claude.ai/api/mcp/auth_callback"
VERIFIER = "v" * 64
CHALLENGE = base64.urlsafe_b64encode(hashlib.sha256(VERIFIER.encode()).digest()).decode().rstrip("=")
LIST = {"jsonrpc": "2.0", "id": 1, "method": "tools/list"}


class Agent:
    """A program that connects the way Claude does."""

    def __init__(self, server, callback=CALLBACK, method="none"):
        self.server, self.callback = server, callback
        self.http = httpx.Client(base_url=server.mcp)
        reply = self.register(callback, method)
        assert reply.status_code == 201, reply.text
        self.id, self.secret = reply.json()["client_id"], reply.json().get("client_secret")

    def register(self, callback, method="none"):
        return self.http.post("/register", json={
            "client_name": "Claude <b>", "redirect_uris": [callback], "token_endpoint_auth_method": method,
            "grant_types": ["authorization_code", "refresh_token"], "response_types": ["code"],
        })  # fmt: skip

    def ask(self, **changes):
        return self.http.get("/authorize", params={
            "response_type": "code", "client_id": self.id, "redirect_uri": self.callback, "state": "s&1",
            "code_challenge": CHALLENGE, "code_challenge_method": "S256", "resource": f"{BASE}/mcp",
        } | changes)  # fmt: skip

    def page(self, **changes):
        reply = self.ask(**changes)
        assert reply.status_code == 302 and reply.headers["location"].startswith(f"{BASE}/approve?")
        return self.http.get(reply.headers["location"].removeprefix(BASE))

    def approve(self, username="owner", password=PASSWORD, **changes):
        sealed = re.search(r'name="request" value="([^"]+)"', self.page(**changes).text)[1]
        return self.http.post("/approve", data={"request": sealed, "username": username, "password": password})

    def code(self, **changes):
        reply = self.approve(**changes)
        assert reply.status_code == 303, reply.text
        target = urlsplit(reply.headers["location"])
        query = parse_qs(target.query)
        assert query["state"] == ["s&1"]
        return query["code"][0]

    def token(self, **form):
        secret = {"client_secret": self.secret} if self.secret else {}
        return self.http.post("/token", data={"client_id": self.id} | secret | form)

    def exchange(self, code, **changes):
        return self.token(**{
            "grant_type": "authorization_code", "code": code, "code_verifier": VERIFIER, "redirect_uri": self.callback,
        } | changes)  # fmt: skip

    def refresh(self, token):
        return self.token(grant_type="refresh_token", refresh_token=token)

    def sign_in(self):
        reply = self.exchange(self.code())
        assert reply.status_code == 200, reply.text
        return reply.json()

    def works(self, token):
        headers = {"Authorization": f"Bearer {token}", "Accept": "application/json, text/event-stream"}
        return self.http.post("/mcp", json=LIST, headers=headers).status_code != 401


def test_discovery(start):
    server = start()
    challenge = httpx.post(server.mcp + "/mcp", json=LIST).headers["www-authenticate"]
    address = re.fullmatch(r'Bearer resource_metadata="(.+)"', challenge)[1]
    assert address.startswith(BASE + "/")
    for path in (address.removeprefix(BASE), "/.well-known/oauth-protected-resource"):
        resource = httpx.get(server.mcp + path).json()
        assert resource["resource"] == f"{BASE}/mcp"
    issuer = resource["authorization_servers"][0]
    found = httpx.get(server.mcp + "/.well-known/oauth-authorization-server").json()
    assert found["issuer"] == issuer and found["code_challenge_methods_supported"] == ["S256"]
    assert "none" in found["token_endpoint_auth_methods_supported"]
    for name in ("authorization", "token", "registration", "revocation"):
        assert found[f"{name}_endpoint"].startswith(BASE + "/")
    assert httpx.get(server.mcp + "/.well-known/openid-configuration").status_code == 404


def test_without_a_public_address_only_the_token_works(start):
    server = start(PUBLIC_URL="")
    assert httpx.post(server.mcp + "/mcp", json=LIST).headers["www-authenticate"] == "Bearer"
    assert httpx.get(server.mcp + "/.well-known/oauth-protected-resource/mcp").status_code == 404
    assert httpx.post(server.mcp + "/register", json={}).status_code == 404


@pytest.mark.parametrize("method", ["none", "client_secret_post"])
def test_signing_in(start, use_tools, method):
    server = start()
    agent = Agent(server, method=method)
    tokens = agent.sign_in()

    async def body(client):
        return {tool.name for tool in (await client.list_tools()).tools}

    assert "status" in use_tools(server, body, tokens["access_token"])
    assert agent.works(TOKEN)  # the fixed token stays
    # The console does not take it.
    assert httpx.get(server.console + "/api/workspace", headers={"Authorization": f"Bearer {tokens['access_token']}"}).status_code == 401
    stored = server.home / "oauth.json"
    assert stored.stat().st_mode & 0o777 == 0o600
    assert not any(tokens[name] in stored.read_text() for name in ("access_token", "refresh_token"))
    # A restart signs nobody out.
    server.stop()
    server.process = subprocess.Popen([sys.executable, "-m", "netherlink_server"], env=server.env)
    for _ in range(100):
        try:
            assert agent.works(tokens["access_token"])
            break
        except httpx.ConnectError:
            time.sleep(0.1)
    assert agent.refresh(tokens["refresh_token"]).status_code == 200


def test_the_page_says_who_asks(start):
    page = Agent(start()).page()
    assert "claude.ai" in page.text and "Claude &lt;b&gt;" in page.text and "read、control" in page.text
    assert "frame-ancestors 'none'" in page.headers["content-security-policy"]
    assert "这台电脑" in Agent(start(), "http://localhost:4000/callback").page().text


def test_only_the_owner_can_approve(start):
    server = start()
    agent = Agent(server)
    for _ in range(5):
        assert agent.approve(password="wrong password").status_code == 401
    assert agent.approve().status_code == 429
    # Strangers cannot lock the owner out of the console.
    login = {"username": "owner", "password": PASSWORD}
    assert httpx.post(server.console + "/api/login", json=login, headers={"Origin": server.console}).status_code == 200


def test_codes_are_bound_and_work_once(start):
    server = start()
    agent, other = Agent(server), Agent(server, "https://other.example/callback")
    code = agent.code()
    assert agent.exchange(code, code_verifier="x" * 64).status_code == 400
    assert agent.exchange(code, redirect_uri="https://claude.ai/else").status_code == 400
    assert other.exchange(code, redirect_uri=CALLBACK).status_code == 400
    assert agent.exchange(code).status_code == 200
    assert agent.exchange(code).json()["error"] == "invalid_grant"


def test_where_codes_may_go(start):
    agent = Agent(start())
    for bad in ("http://evil.example/cb", "javascript://x/%0aalert(1)", "https://a@b.example/", "data:text/html,x", "http://localhost.evil.example/"):
        assert agent.register(bad).status_code == 400, bad
    for good in ("cursor://anysphere.cursor-mcp/oauth/callback", "http://127.0.0.1:33418/", "http://[::1]:5/cb"):
        assert agent.register(good).status_code == 201, good
    assert agent.ask(redirect_uri="https://evil.example/").status_code == 400
    assert agent.ask(client_id=agent.id[:-1] + ("0" if agent.id[-1] != "0" else "1")).status_code == 400
    assert "error=invalid_target" in agent.ask(resource="https://elsewhere.example/mcp").headers["location"]
    local = Agent(agent.server, "http://localhost/callback")
    assert local.page(redirect_uri="http://localhost:3118/callback").status_code == 200
    assert local.ask(redirect_uri="http://localhost:3118/other").status_code == 400
    assert local.ask(redirect_uri="http://127.0.0.1.evil.example:1/callback").status_code == 400
    assert agent.http.get("/approve", params={"request": "x.y"}).status_code == 400


def test_refreshing(start):
    server = start()
    agent = Agent(server)
    first = agent.sign_in()
    second = agent.refresh(first["refresh_token"]).json()
    assert agent.works(second["access_token"])
    third = agent.refresh(first["refresh_token"])  # the answer may have been lost
    assert third.status_code == 200
    assert Agent(server, "https://other.example/cb").refresh(second["refresh_token"]).json()["error"] == "invalid_grant"
    # Much later the used one can only be a copy: nobody keeps access.
    path = server.home / "oauth.json"
    data = json.loads(path.read_text())
    for grant in data["grants"].values():
        grant["refresh"] = {key: used and used - 1000 for key, used in grant["refresh"].items()}
    path.write_text(json.dumps(data))
    assert agent.refresh(first["refresh_token"]).json()["error"] == "invalid_grant"
    assert not agent.works(third.json()["access_token"])
    assert agent.refresh(third.json()["refresh_token"]).json()["error"] == "invalid_grant"


def test_access_ends(start):
    server = start()
    agent = Agent(server)
    tokens = agent.sign_in()
    assert agent.http.post("/revoke", data={"client_id": agent.id, "token": tokens["access_token"]}).status_code == 200
    assert not agent.works(tokens["access_token"])

    tokens = agent.sign_in()
    shown = server.ctl("mcp", "clients").stdout
    assert "claude.ai" in shown and tokens["access_token"] not in shown
    assert server.ctl("mcp", "revoke", "nobody").returncode == 1
    assert server.ctl("mcp", "revoke", shown.split()[0]).returncode == 0
    assert not agent.works(tokens["access_token"])

    tokens = agent.sign_in()
    server.ctl("mcp", "revoke", "all")
    assert not agent.works(tokens["access_token"])

    tokens = agent.sign_in()
    server.ctl("console", "password", "another long password")
    assert not agent.works(tokens["access_token"])
    assert agent.refresh(tokens["refresh_token"]).status_code == 400


def test_tokens_expire(tmp_path, monkeypatch):
    grants = Grants(tmp_path)
    access, refresh = grants.add("login", "client", "", "x", [])
    now = time.time()
    monkeypatch.setattr(time, "time", lambda: now + 3601)
    assert not grants.valid(access, "login") and grants.scopes(refresh, "client", "login") == []
    monkeypatch.setattr(time, "time", lambda: now + 91 * 86400)
    assert grants.scopes(refresh, "client", "login") is None and not grants.list("login")
