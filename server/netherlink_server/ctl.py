"""nlkctl: look up and change how this server is reached.

  nlkctl show                       MCP address and token, console address and login, Tailscale state
  nlkctl mcp token [TOKEN]          replace the MCP token (a random one without TOKEN)
  nlkctl mcp allow GROUP[,GROUP]    tool groups: read, control, exec, sync, worlds
  nlkctl mcp clients                agents that signed in with the console login (OAuth)
  nlkctl mcp revoke ID|all          sign one or all of them out
  nlkctl console user NAME          change the console's user name
  nlkctl console password [PASSWORD | --ask]
                                    change the console's password (random, given, or typed unseen)
  nlkctl connect                    join a Tailscale network: prints the link to open
  nlkctl disconnect                 leave it
  nlkctl tailscale ARGS...          the tailscale command, e.g. status, ip -4, funnel status

Changes count at once and sign out everybody who used the old login.
"""

from __future__ import annotations

import getpass
import os
import sys
import time

from . import credentials, tailscale
from .config import Config, ConfigError, load
from .grants import Grants


def show(config: Config, store: credentials.Store) -> None:
    now = store.get()
    state = tailscale.status(config)
    url = tailscale.public_url(config, state)
    print("MCP")
    print(f"  URL       {url + '/mcp' if url else '(unknown: connect Tailscale or set PUBLIC_URL)'}")
    print(f"  Header    Authorization: Bearer {now.mcp_token}")
    signed_in = len(Grants(config.home).list(now.console_key()))
    print(f"  OAuth     sign in with the console login instead of the header; {signed_in} signed in")
    print(f"  Allowed   {', '.join(now.mcp_allow)}")
    print("Console")
    inside = tailscale.tailnet_url(state)
    print(f"  URL       {f'{inside}:{tailscale.CONSOLE_HTTPS}/' if inside else '(unknown: connect Tailscale)'}")
    print(f"  User      {now.console_user}")
    print(f"  Password  {now.console_password}")
    print("Phone")
    print(f"  Address   {tailscale.phone_address(config, state) or '(unknown: connect Tailscale or set PUBLIC_ADDR)'}")
    print("Tailscale")
    if not config.tailscale_socket:
        print("  State     not used")
        return
    print(f"  State     {state.get('BackendState', 'not running')}")
    if state.get("AuthURL"):
        print(f"  Sign in   {state['AuthURL']}")
    for problem in state.get("Health") or []:
        print(f"  Warning   {problem}")


def main() -> int:
    args = sys.argv[1:]
    try:
        config = load()
        store = credentials.Store(config.home)
        match args:
            case ["show"]:
                show(config, store)
            case ["mcp", "token", *rest] if len(rest) < 2:
                token = rest[0] if rest else credentials.new_token()
                store.change(mcp_token=token)
                print(f"Authorization: Bearer {token}\nUpdate the connector in Claude: the old token no longer works.")
            case ["mcp", "allow", groups]:
                chosen = tuple(group for group in credentials.GROUPS if group in groups.split(","))
                if set(groups.split(",")) - set(chosen):
                    raise ValueError(f"Groups are {', '.join(credentials.GROUPS)}, separated by commas")
                store.change(mcp_allow=chosen)
                print(f"Allowed: {', '.join(chosen)}")
            case ["mcp", "clients"]:
                found = Grants(config.home).list(store.get().console_key())
                for key, grant in found.items():
                    day = lambda seconds: time.strftime("%Y-%m-%d %H:%M", time.gmtime(seconds))
                    print(f"{key}  {grant['target']}  {grant['name'] or '-'}  since {day(grant['created'])}, used {day(grant['used'])} UTC")
                if not found:
                    print("Nobody signed in")
            case ["mcp", "revoke", "all"]:
                print(f"Signed out: {Grants(config.home).clear()}")
            case ["mcp", "revoke", key]:
                if key not in Grants(config.home).list(store.get().console_key()):
                    raise ValueError("No such ID; see: nlkctl mcp clients")
                Grants(config.home).remove(key)
                print(f"Signed out: {key}")
            case ["console", "user", name]:
                store.change(console_user=name)
                print(f"User: {name}")
            case ["console", "password", *rest] if len(rest) < 2:
                if rest == ["--ask"]:
                    password = getpass.getpass("New password: ")
                    if password != getpass.getpass("Again: "):
                        raise ValueError("The passwords differ")
                else:
                    password = rest[0] if rest else credentials.new_password()
                store.change(console_password=password)
                print("Password changed" if rest == ["--ask"] else f"Password: {password}")
            case ["connect" | "disconnect" | "tailscale", *_] if not config.tailscale_socket:
                raise ValueError("TAILSCALE_SOCKET is not set")
            case ["connect"]:
                link = tailscale.connect(config)
                print(f"Open this link in any browser and sign in:\n\n  {link}\n\nThen run: nlkctl show" if link else "Connected")
            case ["disconnect"]:
                tailscale.disconnect(config)
                print("Disconnected")
            case ["tailscale", *rest]:
                sys.stdout.flush()
                os.execvp("tailscale", ["tailscale", f"--socket={config.tailscale_socket}", *rest])
            case _:
                print(__doc__, file=sys.stderr if args else sys.stdout)
                return 2 if args else 0
    except FileNotFoundError as error:
        print(f"nlkctl: {error.filename or 'file'} not found; has the server started?", file=sys.stderr)
        return 1
    except (ConfigError, ValueError, OSError) as error:
        print(f"nlkctl: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
