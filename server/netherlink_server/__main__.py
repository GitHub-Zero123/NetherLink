"""python -m netherlink_server [serve | healthcheck]"""

from __future__ import annotations

import asyncio
import contextlib
import logging
import signal
import sys
import urllib.request

import uvicorn

from . import config as settings
from . import console, tailscale, tools
from .credentials import Store
from .nlk import Activity, Nlk
from .uploads import Uploads

log = logging.getLogger("netherlink")


class Server(uvicorn.Server):
    """Two of these share the process, so neither may take the signals for itself."""

    @contextlib.contextmanager
    def capture_signals(self):
        yield


def http(app, bind: str, port: int) -> Server:
    # No access log: every poll of the console would be a line. No proxy headers: nothing here uses them.
    return Server(
        uvicorn.Config(
            app, host=bind, port=port, log_config=None, access_log=False, server_header=False, proxy_headers=False,
            limit_concurrency=100, timeout_graceful_shutdown=3,
        )
    )  # fmt: skip


async def serve(config: settings.Config) -> None:
    config.home.mkdir(mode=0o700, parents=True, exist_ok=True)
    store = Store(config.home)
    if store.create():
        log.info("created an MCP token and a console login; read them with: nlkctl show")
    log.info("agents may use: %s", ", ".join(store.get().mcp_allow))
    nlk = Nlk(config)
    await nlk.load_schema()
    background = [asyncio.create_task(nlk.supervise())] if config.run_daemon else []
    try:
        if not await nlk.ready():
            raise RuntimeError(f"The nlk daemon did not start; see {config.home / 'daemon.log'}")
        uploads = Uploads(config.uploads, config.upload_limit)
        activity = Activity(nlk)
        background.append(asyncio.create_task(activity.follow()))
        publisher = tailscale.Publisher(config)
        if config.tailscale_socket:
            background.append(asyncio.create_task(publisher.follow()))
        mcp = tools.app(tools.create(config, store, nlk, uploads), store, uploads)
        web = console.Console(config, store, nlk, activity, publisher).app()
        servers = [http(mcp, config.bind, config.mcp_port), http(web, config.console_bind, config.console_port)]
        log.info("MCP on %s:%s, console on %s:%s", config.bind, config.mcp_port, config.console_bind, config.console_port)

        def stop() -> None:
            for server in servers:
                server.should_exit = True

        loop = asyncio.get_running_loop()
        for number in (signal.SIGTERM, signal.SIGINT):
            loop.add_signal_handler(number, stop)
        running = [asyncio.create_task(server.serve()) for server in servers]
        # If one stops, for example because its port is taken, stop the other: the restart policy
        # should see a failure, not half a server.
        done, _ = await asyncio.wait(running, return_when=asyncio.FIRST_COMPLETED)
        failed = not any(server.should_exit for server in servers)
        stop()
        await asyncio.gather(*running)
        if failed:
            raise RuntimeError("A listener stopped unexpectedly")
    finally:
        for task in background:
            task.cancel()
        await asyncio.gather(*background, return_exceptions=True)


def main() -> int:
    command = sys.argv[1] if len(sys.argv) > 1 else "serve"
    if command not in ("serve", "healthcheck"):
        print(__doc__, file=sys.stderr)
        return 2
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s")
    logging.getLogger("mcp").setLevel(logging.WARNING)
    try:
        config = settings.load()
        if command == "healthcheck":
            for port in (config.mcp_port, config.console_port):
                urllib.request.urlopen(f"http://127.0.0.1:{port}/healthz", timeout=5).close()
            return 0
        asyncio.run(serve(config))
    except (settings.ConfigError, RuntimeError, OSError, ValueError) as error:
        log.error("%s", error)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
