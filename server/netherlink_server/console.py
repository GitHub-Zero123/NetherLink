"""The web console: sign-in, the WebAssembly workbench and the few requests it makes."""

from __future__ import annotations

import asyncio
import contextlib
import hashlib
import json
import logging
import os
import secrets
import tempfile
import time
from pathlib import Path
from urllib.parse import urlsplit

from starlette.applications import Starlette
from starlette.exceptions import HTTPException
from starlette.middleware import Middleware
from starlette.middleware.gzip import GZipMiddleware
from starlette.requests import Request
from starlette.responses import JSONResponse, PlainTextResponse, Response
from starlette.routing import Route
from starlette.staticfiles import StaticFiles
from starlette.types import ASGIApp, Message, Receive, Scope, Send

from . import tailscale
from .config import Config
from .credentials import Store, same
from .nlk import Activity, Nlk, Refused, inside

log = logging.getLogger("netherlink.console")

SESSION_SECONDS = 12 * 3600
MAX_SESSIONS = 32
FREE_ATTEMPTS = 5
MAX_LOCK_SECONDS = 300
MAX_BODY = 4 * 1024 * 1024
MAX_PROJECT_FILE = 1024 * 1024
PUBLIC_FILES = frozenset({"login.js", "style.css"})
HEADERS = {
    "Content-Security-Policy": "default-src 'none'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self'; "
    "img-src 'self' data: blob:; connect-src 'self' data:; base-uri 'none'; form-action 'self'; frame-ancestors 'none'",
    "Referrer-Policy": "no-referrer",
    "X-Content-Type-Options": "nosniff",
    "Cross-Origin-Opener-Policy": "same-origin",
    "Cross-Origin-Resource-Policy": "same-origin",
}


class Sessions:
    """Signed-in browsers, by the hash of their cookie. A restart signs everybody out, and so
    does a new user name or password."""

    def __init__(self) -> None:
        self._expiry: dict[str, float] = {}
        self._login = ""

    @staticmethod
    def _key(token: str) -> str:
        return hashlib.sha256(token.encode()).hexdigest()

    def use(self, login: str) -> None:
        if login != self._login:
            self._login = login
            self._expiry.clear()

    def create(self) -> str:
        now = time.monotonic()
        self._expiry = {key: end for key, end in self._expiry.items() if end > now}
        while len(self._expiry) >= MAX_SESSIONS:
            del self._expiry[min(self._expiry, key=self._expiry.__getitem__)]
        token = secrets.token_urlsafe(32)
        self._expiry[self._key(token)] = now + SESSION_SECONDS
        return token

    def valid(self, token: str) -> bool:
        return self._expiry.get(self._key(token), 0) > time.monotonic()

    def end(self, token: str) -> None:
        self._expiry.pop(self._key(token), None)


class Attempts:
    """Slows down password guessing. Counted for the whole console: behind Tailscale every client
    has the proxy's address."""

    def __init__(self) -> None:
        self.failures = 0
        self.locked_until = 0.0

    def remaining(self) -> int:
        return max(0, int(self.locked_until - time.monotonic() + 0.999))

    def failed(self) -> None:
        self.failures += 1
        if self.failures >= FREE_ATTEMPTS:
            delay = min(MAX_LOCK_SECONDS, 15 * 2 ** (self.failures - FREE_ATTEMPTS))
            self.locked_until = time.monotonic() + delay

    def succeeded(self) -> None:
        self.failures = 0


class Guard:
    """Adds the security headers and rejects oversized bodies and requests from other sites."""

    def __init__(self, app: ASGIApp):
        self.app = app

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] != "http":
            return await self.app(scope, receive, send)

        async def with_headers(message: Message) -> None:
            if message["type"] == "http.response.start":
                message["headers"] = [*message.get("headers", ()), *((k.lower().encode(), v.encode()) for k, v in HEADERS.items())]
            await send(message)

        request = Request(scope)
        if request.method not in ("GET", "HEAD"):
            # Browsers always send Origin with these; the cookie alone must not be enough.
            origin = urlsplit(request.headers.get("origin", ""))
            if not origin.netloc or origin.netloc != request.headers.get("host"):
                return await error(403, "请求来源无效")(scope, receive, with_headers)
            length = request.headers.get("content-length", "")
            if not length.isdigit() or int(length) > MAX_BODY:
                return await error(413, "请求过大")(scope, receive, with_headers)
        await self.app(scope, receive, with_headers)


def error(status: int, message: str) -> JSONResponse:
    return JSONResponse({"error": message}, status)


async def json_body(request: Request) -> dict:
    try:
        body = await request.json()
    except ValueError:
        body = None
    if not isinstance(body, dict):
        raise HTTPException(400, "请求格式无效")
    return body


class Console:
    def __init__(self, config: Config, store: Store, nlk: Nlk, activity: Activity, publisher: tailscale.Publisher):
        self.config = config
        self.publisher = publisher
        self.store = store
        self.nlk = nlk
        self.activity = activity
        self.sessions = Sessions()
        self.attempts = Attempts()
        self.checking = asyncio.Lock()
        self.saving = asyncio.Lock()
        self.connecting = asyncio.Lock()
        # The __Host- prefix keeps other hosts from setting this cookie, but it needs HTTPS.
        self.cookie = "nlk" if config.console_insecure else "__Host-nlk"
        self.files = StaticFiles(directory=config.site)
        self.projects = config.home / "environments.json"

    def signed_in(self, request: Request) -> bool:
        self.sessions.use(self.store.get().console_key())
        return self.sessions.valid(request.cookies.get(self.cookie, ""))

    def app(self) -> Starlette:
        def private(handler):
            async def checked(request: Request) -> Response:
                if not self.signed_in(request):
                    return error(401, "请先登录")
                try:
                    response = await handler(request)
                except Refused as refused:
                    return error(400, str(refused))
                response.headers.setdefault("Cache-Control", "no-store")
                return response

            return checked

        return Starlette(
            routes=[
                Route("/api/login", self.login, methods=["POST"]),
                Route("/api/logout", self.logout, methods=["POST"]),
                Route("/api/run", private(self.run), methods=["POST"]),
                Route("/api/activity", private(self.events)),
                Route("/api/workspace", private(self.workspace)),
                Route("/api/workspace", private(self.save_workspace), methods=["PUT"]),
                Route("/api/browse", private(self.browse)),
                Route("/api/project", private(self.project)),
                Route("/api/tailscale", private(self.network)),
                Route("/api/tailscale", private(self.change_network), methods=["POST"]),
                Route("/", self.page),
                Route("/{name}", self.file),
            ],
            middleware=[Middleware(Guard), Middleware(GZipMiddleware, minimum_size=1024)],
            exception_handlers={HTTPException: lambda request, exc: error(exc.status_code, exc.detail)},
        )

    # ---- Signing in ----

    async def login(self, request: Request) -> Response:
        body = await json_body(request)
        username, password = str(body.get("username", "")), str(body.get("password", ""))
        # One at a time: parallel guesses would all pass the check below before the first one counts.
        async with self.checking:
            if wait := self.attempts.remaining():
                return JSONResponse({"error": f"尝试次数过多，请 {wait} 秒后再试"}, 429, {"Retry-After": str(wait)})
            login = self.store.get()
            named, matches = same(username, login.console_user), same(password, login.console_password)
            if not (named and matches):
                self.attempts.failed()
                log.warning("sign-in failed (%d in a row)", self.attempts.failures)
                return error(401, "用户名或密码错误")
            self.attempts.succeeded()
            self.sessions.use(login.console_key())
        log.info("signed in")
        response = JSONResponse({"ok": True})
        response.set_cookie(
            self.cookie, self.sessions.create(), max_age=SESSION_SECONDS, path="/",
            secure=not self.config.console_insecure, httponly=True, samesite="strict",
        )  # fmt: skip
        return response

    async def logout(self, request: Request) -> Response:
        self.sessions.end(request.cookies.get(self.cookie, ""))
        response = JSONResponse({"ok": True})
        response.delete_cookie(
            self.cookie, path="/", secure=not self.config.console_insecure, httponly=True, samesite="strict"
        )
        return response

    # ---- Pages ----

    async def page(self, request: Request) -> Response:
        name = "index.html" if self.signed_in(request) else "login.html"
        response = await self.files.get_response(name, request.scope)
        response.headers["Cache-Control"] = "no-store"
        return response

    async def file(self, request: Request) -> Response:
        name = request.path_params["name"]
        if name == "healthz":
            return PlainTextResponse("ok")
        if name.endswith(".html"):
            raise HTTPException(404, "没有这个页面")
        if name not in PUBLIC_FILES and not self.signed_in(request):
            return error(401, "请先登录")
        response = await self.files.get_response(name, request.scope)
        response.headers["Cache-Control"] = "private, no-cache"  # revalidated, so an upgrade shows at once
        return response

    # ---- Tailscale ----

    async def network(self, request: Request) -> Response:
        return JSONResponse(await asyncio.to_thread(self.publisher.report))

    async def change_network(self, request: Request) -> Response:
        action = (await json_body(request)).get("action")
        if not self.config.tailscale_socket or action not in ("connect", "disconnect"):
            raise HTTPException(400, "这台服务器没有使用 Tailscale" if action else "请求格式无效")
        try:
            async with self.connecting:
                await asyncio.to_thread(getattr(tailscale, action), self.config)
        except ValueError as problem:
            raise Refused(f"Tailscale：{problem}") from problem
        log.info("tailscale %s", action)
        return JSONResponse(await asyncio.to_thread(self.publisher.report))

    # ---- Workbench ----

    async def run(self, request: Request) -> Response:
        body = await json_body(request)
        args, device = body.get("args"), body.get("device", "")
        if not isinstance(args, list) or not all(isinstance(arg, str) for arg in args) or not isinstance(device, str):
            raise HTTPException(400, "请求格式无效")
        return JSONResponse((await self.nlk.run(args, device)).to_json())

    async def events(self, request: Request) -> Response:
        cursor = request.query_params.get("after", "0")
        if not cursor.isdigit() or len(cursor) > 19:
            raise HTTPException(400, "请求格式无效")
        state = await self.activity.after(int(cursor))
        return Response(status_code=204) if state is None else JSONResponse(state)

    def _projects(self) -> tuple[bytes, str]:
        data = self.projects.read_bytes() if self.projects.is_file() else b""
        return data, '"' + hashlib.sha256(data).hexdigest() + '"'

    async def workspace(self, request: Request) -> Response:
        data, version = self._projects()
        return Response(data, media_type="application/json", headers={"ETag": version})

    async def save_workspace(self, request: Request) -> Response:
        data = await request.body()
        try:
            valid = isinstance(json.loads(data), dict)
        except ValueError:
            valid = False
        if not valid:
            raise HTTPException(400, "项目配置无效")
        async with self.saving:
            # Two tabs edit the same file; the later one must not silently undo the earlier one.
            if request.headers.get("if-match", "").removeprefix("W/") != self._projects()[1]:
                raise HTTPException(412, "项目已在别处修改")
            handle, temporary = tempfile.mkstemp(dir=self.config.home, prefix=".environments-")
            try:
                with os.fdopen(handle, "wb") as out:
                    out.write(data)
                os.replace(temporary, self.projects)
            except BaseException:
                with contextlib.suppress(OSError):
                    os.unlink(temporary)
                raise
            return JSONResponse({"version": self._projects()[1]})

    def _allowed(self, text: str) -> Path:
        path = Path(text).resolve() if "\0" not in text else Path("/")
        if not inside(path, self.config.uploads):
            raise Refused("只能选择推送到服务器的 Mod")
        return path

    async def browse(self, request: Request) -> Response:
        root = self.config.uploads.resolve()
        path = self._allowed(request.query_params.get("path") or str(root))
        folders, files = [], []
        try:
            for item in sorted(path.iterdir(), key=lambda item: item.name.lower())[:2000]:
                entry = {"name": item.name, "path": str(item)}
                if item.is_dir() and not item.name.startswith("."):
                    folders.append(entry)
                elif item.name.endswith(".json") and item.is_file():
                    files.append(entry)
        except OSError as problem:
            raise Refused(f"无法读取目录：{problem.strerror}") from problem
        # The list of mods is not itself a mod to choose.
        shown, parent = ("", "") if path == root else (str(path), str(path.parent))
        return JSONResponse({"path": shown, "parent": parent, "folders": folders, "files": files})

    async def project(self, request: Request) -> Response:
        path = self._allowed(request.query_params.get("path", ""))
        if path.suffix != ".json" or not path.is_file() or path.stat().st_size > MAX_PROJECT_FILE:
            raise Refused("不是可用的项目文件")
        return PlainTextResponse(path.read_text(errors="replace"))
