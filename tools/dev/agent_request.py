"""开发机自动化：经 AgentService 向游戏内运行时发请求，并取回结构化结果（PC 链路就绪前的本机入口）。

仅用于开发 NetherLink 本身（依赖 adb；AgentService 不导出，需要 adb root）。

用法：
  python tools/dev/agent_request.py exec client "1 + 1"
  python tools/dev/agent_request.py exec server "import mod.server.extraServerApi as s\n_result = s.GetLevelId()"
  python tools/dev/agent_request.py ping
  python tools/dev/agent_request.py raw <method> '<params json>'
"""

import json
import os
import subprocess
import sys
import time
import uuid

SDK = os.environ.get("ANDROID_HOME", r"D:\\Android\\Sdk")
ADB = os.path.join(SDK, "platform-tools", "adb.exe" if os.name == "nt" else "adb")
PACKAGE = "dev.netherlink"
RESULT_DIR = "/sdcard/Android/data/%s/files/agent/requests" % PACKAGE


def adb(*args, check=True):
    result = subprocess.run([ADB, *args], capture_output=True)
    if check and result.returncode != 0:
        raise SystemExit(result.stderr.decode("utf-8", "replace") or "adb failed")
    return result.stdout.decode("utf-8", "replace")


def request(method, params, timeout_ms=30000):
    request_id = uuid.uuid4().hex[:16]
    # params 经 base64 之外的最简方式传递：am 的 --es 会保留字符串原样（含换行需转义）
    adb("shell", "am", "startservice", "-n", PACKAGE + "/.agent.AgentService",
        "-a", "dev.netherlink.agent.REQUEST",
        "--es", "method", method,
        "--es", "params_json", "'" + json.dumps(params, ensure_ascii=True).replace("'", "'\\''") + "'",
        "--es", "request_id", request_id,
        "--ei", "timeout_ms", str(timeout_ms))
    path = "%s/%s.json" % (RESULT_DIR, request_id)
    deadline = time.time() + timeout_ms / 1000.0 + 10
    while time.time() < deadline:
        text = adb("shell", "cat", path, check=False)
        if text.strip().startswith("{"):
            return json.loads(text)
        time.sleep(0.3)
    return {"ok": False, "error": {"code": "timeout", "message": "no result file from the agent"}}


def main(argv):
    if not argv:
        print(__doc__)
        return 2
    if argv[0] == "exec" and len(argv) == 3:
        code = argv[2].replace("\\n", "\n")
        result = request("py.exec", {"side": argv[1], "code": code})
    elif argv[0] == "ping":
        result = request("runtime.ping", {})
    elif argv[0] == "raw" and len(argv) == 3:
        result = request(argv[1], json.loads(argv[2]))
    else:
        print(__doc__)
        return 2
    print(json.dumps(result, ensure_ascii=False, indent=1))
    return 0 if result.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
