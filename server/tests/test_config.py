import pytest

from netherlink_server import tailscale
from netherlink_server.config import Config, ConfigError, load
from netherlink_server.credentials import Store


def test_first_start_makes_up_credentials(tmp_path):
    store = Store(tmp_path)
    assert store.create() and not store.create()
    first = store.get()
    assert len(first.mcp_token) == 64 and first.mcp_allow == ("read", "control")
    assert store.change(console_user="me").mcp_token == first.mcp_token
    for bad in ({"mcp_token": "short"}, {"mcp_token": "x" * 40 + "\n"}, {"mcp_allow": ("all",)}, {"console_user": ""}):
        with pytest.raises(ValueError):
            store.change(**bad)
    assert store.get().console_user == "me"


def test_addresses():
    state = {"BackendState": "Running", "Self": {"DNSName": "nlk.tail1.ts.net.", "TailscaleIPs": ["fd7a::1", "100.64.0.9"]}}
    assert tailscale.phone_address(Config(), state) == "100.64.0.9:47100"
    assert tailscale.phone_address(Config(public_address="host:1"), state) == "host:1"
    assert tailscale.phone_address(Config(), {"BackendState": "NeedsLogin"}) == ""
    assert tailscale.public_url(Config(), state) == "https://nlk.tail1.ts.net"
    assert tailscale.public_url(Config(), {}) == ""


@pytest.mark.parametrize("env", [{"PUBLIC_URL": "http://x"}, {"PUBLIC_URL": "https://x/y"}, {"MCP_PORT": "x"}])
def test_refuses_to_start(env):
    with pytest.raises(ConfigError):
        load(env)
