#!/usr/bin/env python3
"""Stands in for mcdk-asst-lite --stdio: answers one question and ends with its input."""

import json
import sys

for line in sys.stdin:
    message = json.loads(line)
    if message.get("method") != "tools/call":
        continue
    tool, command = message["params"]["name"], message["params"]["arguments"]["command"]
    result = {"isError": False, "content": [{"type": "text", "text": f"{tool}: {command}"}]}
    if command == "api nothing":
        result["content"] = []
    if command == "read missing":
        result = {"isError": True, "content": [{"type": "text", "text": "file not found: missing"}]}
    print(json.dumps({"jsonrpc": "2.0", "id": message["id"], "result": result}), flush=True)
