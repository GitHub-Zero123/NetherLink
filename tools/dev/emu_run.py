"""开发机自动化：在模拟器/测试机上跑一次宿主启动，并收集证据。

仅用于开发 NetherLink 本身（依赖 adb），不属于产品链路。

用法：
  python tools/dev/emu_run.py [--build] [--install] [--params TEXT] [--wait SECONDS] [--serial SERIAL]

输出：local/runs/<时间>/ 下保存 logcat 全量、NetherLink 阶段记录、bootstrap.jsonl 与截图；
stdout 只打印阶段摘要和首个失败原因，避免刷屏。
"""

import argparse
import datetime
import json
import os
import subprocess
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
SDK = os.environ.get("ANDROID_HOME", r"D:\Android\Sdk")
ADB = os.path.join(SDK, "platform-tools", "adb.exe" if os.name == "nt" else "adb")
APK = os.path.join(ROOT, "android", "app", "build", "outputs", "apk", "debug", "app-debug.apk")
PACKAGE = "dev.netherlink"


def adb(args, serial=None, check=True, capture=True, timeout=600):
    cmd = [ADB] + (["-s", serial] if serial else []) + args
    result = subprocess.run(cmd, capture_output=capture, timeout=timeout)
    if check and result.returncode != 0:
        sys.stderr.write(result.stderr.decode("utf-8", "replace") if capture else "")
        raise SystemExit("adb failed: " + " ".join(args))
    return result.stdout if capture else b""


def build():
    env = dict(os.environ)
    env.setdefault("JAVA_HOME", r"D:\Android\jdk-17")
    gradlew = os.path.join(ROOT, "android", "gradlew.bat" if os.name == "nt" else "gradlew")
    # 限制并发，避免和模拟器抢资源
    subprocess.run([gradlew, "assembleDebug", "--console=plain", "--max-workers=2", "-q"],
                   cwd=os.path.join(ROOT, "android"), env=env, check=True, shell=(os.name == "nt"))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", action="store_true")
    parser.add_argument("--install", action="store_true")
    parser.add_argument("--params", default=None)
    parser.add_argument("--wait", type=int, default=45, help="最长等待秒数（配合 --until 时为超时上限）")
    parser.add_argument("--until", default=None,
                        help="设备上的文件路径：其中出现 --until-text 时立即结束等待，不必等满 --wait")
    parser.add_argument("--until-text", default='"event": "done"')
    parser.add_argument("--serial", default=None)
    parser.add_argument("--no-shot", action="store_true")
    parser.add_argument("--runtime-port", type=int, default=0, help="游戏内运行时连接的本机端口")
    parser.add_argument("--runtime-token", default=None)
    parser.add_argument("--script", default=None,
                        help="本地 Python 2 脚本：推送到设备，进世界后在游戏内 execfile，结果拉回运行目录")
    args = parser.parse_args()

    if args.build:
        build()
    if args.install or args.build:
        adb(["install", "-r", APK], args.serial)

    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    out = os.path.join(ROOT, "local", "runs", stamp)
    os.makedirs(out, exist_ok=True)

    device_script = None
    if args.script:
        device_dir = "/sdcard/Android/data/%s/files/debug" % PACKAGE
        device_script = device_dir + "/" + os.path.basename(args.script)
        adb(["shell", "mkdir", "-p", device_dir], args.serial)
        adb(["shell", "rm", "-f", device_script + ".json"], args.serial, check=False)
        adb(["push", args.script, device_script], args.serial)

    # 每次从干净状态开始：结束上次留下的启动器与游戏进程，避免意图被投递给旧实例
    adb(["shell", "am", "force-stop", PACKAGE], args.serial)
    adb(["logcat", "-c"], args.serial)
    start = ["shell", "am", "start", "-n", PACKAGE + "/.app.LauncherActivity",
             "-a", "dev.netherlink.debug.LAUNCH", "--ez", "confirm", "true"]
    if args.params:
        start += ["--es", "params", args.params]
    if device_script:
        start += ["--es", "script", device_script]
    if args.runtime_port and args.runtime_token:
        start += ["--ei", "runtime_port", str(args.runtime_port), "--es", "runtime_token", args.runtime_token]
    adb(start, args.serial)

    deadline = time.time() + args.wait
    while time.time() < deadline:
        time.sleep(3)
        if args.until:
            check = subprocess.run([ADB] + (["-s", args.serial] if args.serial else []) +
                                   ["shell", "grep", "-q", "-F", args.until_text, args.until], capture_output=True)
            if check.returncode == 0:
                print("until: matched after %ds" % int(args.wait - (deadline - time.time())))
                break

    pid = adb(["shell", "pidof", PACKAGE + ":game"], args.serial, check=False).decode().strip()
    if device_script:
        result = adb(["shell", "cat", device_script + ".json"], args.serial, check=False)
        with open(os.path.join(out, os.path.basename(args.script) + ".json"), "wb") as f:
            f.write(result)
    logcat = adb(["logcat", "-d", "-v", "threadtime"], args.serial)
    with open(os.path.join(out, "logcat.txt"), "wb") as f:
        f.write(logcat)
    if not args.no_shot:
        with open(os.path.join(out, "screen.png"), "wb") as f:
            f.write(adb(["exec-out", "screencap", "-p"], args.serial))

    stages = []
    for line in logcat.decode("utf-8", "replace").splitlines():
        marker = " NetherLink: {"
        if marker in line:
            try:
                stages.append(json.loads(line.split(" NetherLink: ", 1)[1]))
            except json.JSONDecodeError:
                pass
    with open(os.path.join(out, "stages.jsonl"), "w", encoding="utf-8") as f:
        for row in stages:
            f.write(json.dumps(row, ensure_ascii=False) + "\n")

    print("run dir:", out)
    print("game pid:", pid or "(not running)")
    first_failure = None
    for row in stages:
        detail = row.get("detail") or {}
        extra = ""
        if "elapsed_ms" in detail:
            extra = " %sms" % detail["elapsed_ms"]
        for key in ("step", "attempt", "accepted", "code", "top_screen", "killed_children"):
            if key in detail:
                extra += " %s=%s" % (key, detail[key])
        if row.get("stage") == "py_result" and not detail.get("accepted"):
            extra += " result=" + str(detail.get("result"))[:200]
        print("  %-8s pid=%-6s %-22s%s" % (row.get("loader"), row.get("pid"), row.get("stage"), extra))
        if first_failure is None and ("failed" in row.get("stage", "") or row.get("stage") == "uncaught_exception"):
            first_failure = row
    if first_failure:
        detail = first_failure.get("detail") or {}
        err = detail.get("error", detail)
        print("first failure:", first_failure.get("stage"))
        for cause in err.get("causes", [])[:4]:
            print("   cause:", cause[:300])
        stack = err.get("stack", "")
        print("\n".join("   " + l for l in stack.splitlines()[:14]))

    # 进程内最后的关键行（非 NetherLink），帮助判断 onCreate 之后卡在哪里
    keywords = ("MCPE", "MinecraftPlatform", "FATAL", "AndroidRuntime", "libc", "DEBUG", "minecraftpe")
    tail = [l for l in logcat.decode("utf-8", "replace").splitlines()
            if pid and (" %s " % pid) in l and any(k in l for k in keywords)]
    print("game-process key lines (last 25 of %d):" % len(tail))
    for l in tail[-25:]:
        print("   " + l[:240])


if __name__ == "__main__":
    main()
