"""OAuth sign-in for agents: programs register themselves, the owner lets them in with the console login.

The protocol is the MCP SDK's. This adds the page where the owner decides and where tokens are kept.
Everything here is reachable from the internet without credentials, so nothing is stored until the
owner has signed in, and guesses are slowed down.
"""

from __future__ import annotations

import asyncio
import base64
import hashlib
import logging
import secrets
import time
from html import escape
from urllib.parse import urlsplit

from mcp.server.auth.provider import (
    AccessToken,
    AuthorizationCode,
    AuthorizationParams,
    AuthorizeError,
    RefreshToken,
    RegistrationError,
    TokenError,
    construct_redirect_uri,
)
from mcp.server.auth.routes import create_auth_routes, create_protected_resource_routes
from mcp.server.auth.settings import ClientRegistrationOptions, RevocationOptions
from mcp.shared.auth import InvalidRedirectUriError, OAuthClientInformationFull, OAuthToken
from pydantic import AnyHttpUrl, AnyUrl
from starlette.applications import Starlette
from starlette.requests import Request
from starlette.responses import HTMLResponse, RedirectResponse, Response
from starlette.routing import Route

from . import tailscale
from .config import Config
from .console import Attempts
from .credentials import Store, same
from .grants import ACCESS_SECONDS, Grants

log = logging.getLogger("netherlink.oauth")

METADATA = "/.well-known/oauth-protected-resource"
PATHS = frozenset({"/authorize", "/token", "/register", "/revoke", "/approve"})
LOOPBACK = frozenset({"localhost", "127.0.0.1", "[::1]"})
APP_SCHEMES = frozenset({"cursor", "vscode", "vscode-insiders", "windsurf"})
APPROVE_SECONDS, CODE_SECONDS = 600, 120
MAX_FORM = 32 * 1024
ADDRESS_SECONDS = 30

STYLE = """
:root { color-scheme: light dark; --bg: #eee; --card: #fff; --text: #1c1c1c; --muted: #686868; --line: #d9d9d9; --bad: #c4313b; }
@media (prefers-color-scheme: dark) {
  :root { --bg: #101010; --card: #1a1a1a; --text: #e4e4e4; --muted: #9d9d9d; --line: #333; --bad: #f27d7a; } }
* { box-sizing: border-box; }
body { margin: 0; min-height: 100vh; display: grid; place-items: center; padding: 16px; background: var(--bg);
  color: var(--text); font: 14px/1.6 system-ui, "PingFang SC", "Microsoft YaHei", sans-serif; }
main { display: grid; gap: 16px; width: min(380px, 100%); padding: 28px; border-radius: 16px; background: var(--card); }
form { display: grid; gap: 16px; }
h1, p { margin: 0; overflow-wrap: anywhere; }
h1 { font-size: 20px; }
.target { padding: 12px; border: 1px solid var(--line); border-radius: 10px; }
.target strong { display: block; font-size: 17px; }
.muted, label { color: var(--muted); }
.error { color: var(--bad); }
label { display: grid; gap: 6px; }
input { padding: 10px 12px; border: 1px solid var(--line); border-radius: 10px; background: var(--bg); color: var(--text);
  font: inherit; font-size: 16px; }
button { padding: 10px 16px; border: 0; border-radius: 10px; background: var(--text); color: var(--card); font: inherit; cursor: pointer; }
"""
HEADERS = {
    # No form-action: browsers would apply it to the redirect back to the program as well.
    "Content-Security-Policy": "default-src 'none'; base-uri 'none'; frame-ancestors 'none'; style-src 'sha256-"
    + base64.b64encode(hashlib.sha256(STYLE.encode()).digest()).decode() + "'",
    "Cache-Control": "no-store",
    "Referrer-Policy": "no-referrer",
    "X-Content-Type-Options": "nosniff",
}  # fmt: skip


def page(title: str, body: str, status: int = 200, headers: dict[str, str] | None = None) -> HTMLResponse:
    return HTMLResponse(
        f'<!doctype html><html lang="zh-CN"><head><meta charset="utf-8"><meta name="viewport" '
        f'content="width=device-width, initial-scale=1"><title>{title} · NetherLink</title><style>{STYLE}</style>'
        f"</head><body><main><h1>{title}</h1>{body}</main></body></html>",
        status, HEADERS | (headers or {}),
    )  # fmt: skip


def acceptable(uri: str) -> bool:
    """Where a code may be sent: a website, a program on the owner's computer or a known app."""
    parts = urlsplit(uri)
    if parts.fragment or parts.username is not None or not parts.netloc:
        return False
    return parts.scheme == "https" or parts.scheme in APP_SCHEMES or (parts.scheme == "http" and loopback(uri))


def loopback(uri: str) -> bool:
    return urlsplit(uri).netloc.rpartition("@")[2].removesuffix(f":{urlsplit(uri).port}") in LOOPBACK


class Client(OAuthClientInformationFull):
    def validate_redirect_uri(self, redirect_uri: AnyUrl | None) -> AnyUrl:
        try:
            return super().validate_redirect_uri(redirect_uri)
        except InvalidRedirectUriError:
            # Programs on a computer listen on a different port each time (RFC 8252).
            if redirect_uri is not None and loopback(str(redirect_uri)):
                same_place = lambda uri: urlsplit(str(uri))._replace(netloc=urlsplit(str(uri)).hostname or "")
                for known in self.redirect_uris or []:
                    if loopback(str(known)) and same_place(known) == same_place(redirect_uri):
                        return redirect_uri
            raise

    def validate_scope(self, requested_scope: str | None) -> list[str] | None:
        return requested_scope.split() if requested_scope else None  # they mean nothing here: see mcp_allow


class Provider:
    """What the SDK's OAuth endpoints ask."""

    def __init__(self, store: Store, grants: Grants, base: str):
        self.store = store
        self.grants = grants
        self.base = base
        self.codes: dict[str, tuple[AuthorizationCode, str]] = {}

    def login(self) -> str:
        return self.store.get().console_key()

    async def register_client(self, client_info: OAuthClientInformationFull) -> None:
        uris = [str(uri) for uri in client_info.redirect_uris or []]
        if not uris or len(uris) > 10 or sum(map(len, uris)) > 2000 or not all(map(acceptable, uris)):
            raise RegistrationError("invalid_redirect_uri", "Use https, a loopback address or a known app")
        name = "".join(char for char in client_info.client_name or "" if char.isprintable())[:60]
        method = client_info.token_endpoint_auth_method
        # The id carries the registration itself. The SDK answers with this same object.
        client_info.client_id = self.grants.seal("client", {"name": name, "uris": uris, "method": method})
        if client_info.client_secret:
            client_info.client_secret = self.grants.secret(client_info.client_id)

    async def get_client(self, client_id: str) -> Client | None:
        known = self.grants.unseal("client", client_id)
        if known is None:
            return None
        secret = None if known["method"] == "none" else self.grants.secret(client_id)
        return Client(
            client_id=client_id, client_secret=secret, client_name=known["name"], redirect_uris=known["uris"],
            token_endpoint_auth_method=known["method"],
        )  # fmt: skip

    async def authorize(self, client: OAuthClientInformationFull, params: AuthorizationParams) -> str:
        if params.resource and params.resource.rstrip("/") not in (self.base, f"{self.base}/mcp"):
            raise AuthorizeError("invalid_target", "This server only signs in to its own /mcp")
        request = {"client": client.client_id, "params": params.model_dump(mode="json"), "until": time.time() + APPROVE_SECONDS}
        return f"{self.base}/approve?request={self.grants.seal('request', request)}"

    def approved(self, client: Client, params: AuthorizationParams) -> str:
        now = time.time()
        self.codes = {key: value for key, value in self.codes.items() if value[0].expires_at > now}
        code = AuthorizationCode(
            code=secrets.token_urlsafe(32), scopes=params.scopes or [], expires_at=now + CODE_SECONDS,
            client_id=client.client_id, code_challenge=params.code_challenge, redirect_uri=params.redirect_uri,
            redirect_uri_provided_explicitly=params.redirect_uri_provided_explicitly, resource=params.resource,
        )  # fmt: skip
        self.codes[code.code] = (code, self.login())
        return construct_redirect_uri(str(params.redirect_uri), code=code.code, state=params.state)

    async def load_authorization_code(self, client: Client, authorization_code: str) -> AuthorizationCode | None:
        found = self.codes.get(authorization_code)
        return found[0] if found and found[1] == self.login() else None

    async def exchange_authorization_code(self, client: Client, authorization_code: AuthorizationCode) -> OAuthToken:
        if self.codes.pop(authorization_code.code, None) is None:
            raise TokenError("invalid_grant", "authorization code does not exist")
        target, scopes = urlsplit(str(authorization_code.redirect_uri)).netloc, authorization_code.scopes
        pair = self.grants.add(self.login(), client.client_id, client.client_name or "", target, scopes)
        log.info("an agent signed in: %s", target)
        return self._token(pair, scopes)

    async def load_refresh_token(self, client: Client, refresh_token: str) -> RefreshToken | None:
        scopes = self.grants.scopes(refresh_token, client.client_id, self.login())
        return None if scopes is None else RefreshToken(token=refresh_token, client_id=client.client_id, scopes=scopes)

    async def exchange_refresh_token(self, client: Client, refresh_token: RefreshToken, scopes: list[str]) -> OAuthToken:
        pair = self.grants.renew(refresh_token.token, self.login())
        if pair is None:
            raise TokenError("invalid_grant", "refresh token does not exist")
        return self._token(pair, scopes)

    @staticmethod
    def _token(pair: tuple[str, str], scopes: list[str]) -> OAuthToken:
        return OAuthToken(
            access_token=pair[0], refresh_token=pair[1], token_type="Bearer", expires_in=ACCESS_SECONDS,
            scope=" ".join(scopes) or None,
        )  # fmt: skip

    async def load_access_token(self, token: str) -> AccessToken | None:
        owner = self.grants.owner(token, self.login())  # only revocation asks this
        return AccessToken(token=token, client_id=owner, scopes=[]) if owner else None

    async def revoke_token(self, token: AccessToken | RefreshToken) -> None:
        self.grants.remove_token(token.token, token.client_id)


class SignIn:
    def __init__(self, config: Config, store: Store):
        self.config = config
        self.store = store
        self.grants = Grants(config.home)
        self.attempts = Attempts()  # not the console's: strangers can use these up
        self.checking = asyncio.Lock()
        self._base, self._looked = "", float("-inf")
        self._served: tuple[Provider, Starlette] | None = None

    async def base(self) -> str:
        """The public address, which can change while running: connecting Tailscale sets it."""
        if self.config.public_url:
            return self.config.public_url
        if time.monotonic() - self._looked > ADDRESS_SECONDS:
            self._looked = time.monotonic()
            state = await asyncio.to_thread(tailscale.status, self.config)
            self._base = tailscale.public_url(self.config, state)
        return self._base

    def accepts(self, token: str) -> bool:
        return self.grants.valid(token, self.store.get().console_key())

    async def challenge(self) -> str:
        base = await self.base()
        return f'Bearer resource_metadata="{base}{METADATA}/mcp"' if base else "Bearer"

    async def app(self) -> Starlette | None:
        """The OAuth endpoints, or None while nobody can reach this server from outside."""
        base = await self.base()
        if not base:
            return None
        if self._served is None or self._served[0].base != base:
            provider = Provider(self.store, self.grants, base)
            issuer = AnyHttpUrl(base)
            described = create_protected_resource_routes(AnyHttpUrl(f"{base}/mcp"), [issuer], resource_name="NetherLink")
            routes = [
                *create_auth_routes(
                    provider, issuer,
                    client_registration_options=ClientRegistrationOptions(enabled=True),
                    revocation_options=RevocationOptions(enabled=True),
                ),
                *described,
                Route(METADATA, described[0].endpoint, methods=["GET", "OPTIONS"]),
                Route("/approve", self.approve, methods=["GET", "POST"]),
            ]  # fmt: skip
            self._served = (provider, Starlette(routes=routes))
        return self._served[1]

    # ---- The page where the owner decides ----

    async def approve(self, request: Request) -> Response:
        provider = self._served[0]
        form = {}
        if request.method == "POST":
            length = request.headers.get("content-length", "")
            if not length.isdigit() or int(length) > MAX_FORM:
                return page("请求过大", "<p>请回到原来的程序重新连接。</p>", 413)
            form = await request.form()
        sealed = str(form.get("request", "") or request.query_params.get("request", ""))
        asked = self.grants.unseal("request", sealed)
        client = await provider.get_client(asked["client"]) if asked and asked["until"] > time.time() else None
        if client is None:
            return page("链接已失效", "<p>请回到原来的程序，重新点一次连接。</p>", 400)
        params = AuthorizationParams.model_validate(asked["params"])
        if request.method != "POST":
            return self.question(client, params, sealed)
        username, password = str(form.get("username", "")), str(form.get("password", ""))
        async with self.checking:  # one at a time, or parallel guesses would all pass before the first counts
            if wait := self.attempts.remaining():
                return self.question(client, params, sealed, f"尝试次数过多，请 {wait} 秒后再试", 429, {"Retry-After": str(wait)})
            login = self.store.get()
            named, matches = same(username, login.console_user), same(password, login.console_password)
            if not (named and matches):
                self.attempts.failed()
                log.warning("sign-in of an agent failed (%d in a row)", self.attempts.failures)
                return self.question(client, params, sealed, "用户名或密码错误", 401)
            self.attempts.succeeded()
        return RedirectResponse(provider.approved(client, params), 303, HEADERS)

    def question(
        self, client: Client, params: AuthorizationParams, sealed: str, error: str = "", status: int = 200,
        headers: dict[str, str] | None = None,
    ) -> Response:  # fmt: skip
        uri = str(params.redirect_uri)
        place = urlsplit(uri).hostname if urlsplit(uri).scheme in ("http", "https") else f"{urlsplit(uri).scheme} 应用"
        warning = (
            "授权会交给<b>正在使用的这台电脑</b>上的程序。只有刚刚是你自己在这台电脑上发起连接时才继续。"
            if loopback(uri) else "只有刚刚是你自己从这个网站或应用发起连接时才继续。"
        )  # fmt: skip
        groups = escape("、".join(self.store.get().mcp_allow))
        problem = f'<p class="error" role="alert">{escape(error)}</p>' if error else ""
        return page(
            "允许连接手机游戏？",
            f'<div class="target"><span class="muted">授权后跳转到</span><strong>{escape(place or "")}</strong>'
            f'<span class="muted">自称：{escape(client.client_name or "未命名")}</span></div>'
            f"<p>它将能使用这些权限：{groups}</p><p>{warning}</p>"
            f'<form method="post" action="/approve"><input type="hidden" name="request" value="{escape(sealed)}">'
            '<label>后台用户名<input name="username" autocomplete="username" autocapitalize="off" required></label>'
            '<label>后台密码<input name="password" type="password" autocomplete="current-password" required></label>'
            f'{problem}<button>登录并允许</button></form><p class="muted">不想授权就关闭这个页面。</p>',
            status, headers,
        )  # fmt: skip
