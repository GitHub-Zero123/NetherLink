#!/usr/bin/env python3
"""Windows 本地安卓运行环境 Spike 原型（WHPX + 极简横屏无头配置 + 快照秒启 + 零人工连接 nlk）。

只用于验证 Windows 原生运行安卓网易 MC dev 版（com.netease.mctest）的可行性与性能指标，
所有运行态文件全部隔离在 local/win-runtime/ 下，不修改用户原有的 AVD 与 NetherLink 配置。

用法：
  python tools/spike/win_runtime/win_runtime.py init [--gpu angle_indirect|host|swiftshader_indirect] [--window]
  python tools/spike/win_runtime/win_runtime.py up [--window] [--cold]
  python tools/spike/win_runtime/win_runtime.py smoke [--world nl_win_spike]
  python tools/spike/win_runtime/win_runtime.py audit
  python tools/spike/win_runtime/win_runtime.py down
"""

import argparse
import glob
import json
import os
import secrets
import shutil
import struct
import subprocess
import sys
import time
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
RUNTIME_DIR = os.path.join(ROOT, "local", "win-runtime")
AVD_HOME = os.path.join(RUNTIME_DIR, "avd")
NLK_HOME = os.path.join(RUNTIME_DIR, "nlk-home")
STATE_FILE = os.path.join(RUNTIME_DIR, "state.json")

AVD_NAME = "NetherLink_WinRuntime"
CONSOLE_PORT = 5580
SERIAL = f"emulator-{CONSOLE_PORT}"
DAEMON_PORT = 47199
DAEMON_LISTEN = f"nl+tcp://127.0.0.1:{DAEMON_PORT}"
GUEST_ENDPOINT = f"nl+tcp://10.0.2.2:{DAEMON_PORT}"
SNAPSHOT_NAME = "nl_ready"

PACKAGE_NL = "dev.netherlink"
PACKAGE_DEV = "com.netease.mctest"


def find_sdk():
    for key in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        val = os.environ.get(key)
        if val and os.path.isdir(val):
            return val
    default = r"D:\Android\Sdk"
    if os.path.isdir(default):
        return default
    raise SystemExit("Android SDK not found. Set ANDROID_HOME.")


def find_nlk():
    candidates = [
        os.path.join(ROOT, "build", "x64-msvc-release", "src", "host", "cli", "nlk.exe"),
        os.path.join(ROOT, "build", "x64-msvc-debug", "src", "host", "cli", "nlk.exe"),
    ]
    for path in candidates:
        if os.path.isfile(path):
            return path
    raise SystemExit("nlk.exe not found under build/. Build x64-msvc-release first.")


def find_dev_apk():
    apks = sorted(glob.glob(os.path.join(ROOT, "local", "apk", "*.apk")))
    if not apks:
        raise SystemExit("No dev APK found in local/apk/*.apk")
    return apks[-1]


def find_nl_apk():
    candidates = [
        os.path.join(ROOT, "android", "app", "build", "outputs", "apk", "debug", "app-debug.apk"),
        os.path.join(ROOT, "android", "app", "build", "outputs", "apk", "release", "app-release.apk"),
    ]
    for path in candidates:
        if os.path.isfile(path):
            return path
    raise SystemExit("NetherLink APK not found under android/app/build/outputs/apk/.")


def load_state():
    if os.path.isfile(STATE_FILE):
        with open(STATE_FILE, "r", encoding="utf-8") as f:
            return json.load(f)
    return {}


def save_state(state):
    os.makedirs(RUNTIME_DIR, exist_ok=True)
    with open(STATE_FILE, "w", encoding="utf-8") as f:
        json.dump(state, f, indent=2, ensure_ascii=False)


def nlk_env():
    env = dict(os.environ)
    env["NLK_HOME"] = NLK_HOME
    env["NLK_LISTEN"] = DAEMON_LISTEN
    return env


def run_nlk(nlk, *args, timeout=180):
    t0 = time.perf_counter()
    proc = subprocess.run(
        [nlk, "--json"] + list(args),
        env=nlk_env(),
        capture_output=True,
        timeout=timeout,
    )
    dt = round(time.perf_counter() - t0, 3)
    text = proc.stdout.decode("utf-8", "replace").strip()
    try:
        data = json.loads(text) if text else {}
    except ValueError:
        data = {"raw": text, "stderr": proc.stderr.decode("utf-8", "replace").strip()}
    data["_exit"] = proc.returncode
    data["_seconds"] = dt
    return data


def adb_cmd(sdk, *args, serial=SERIAL, check=True, timeout=120):
    adb = os.path.join(sdk, "platform-tools", "adb.exe")
    cmd = [adb] + (["-s", serial] if serial else []) + list(args)
    proc = subprocess.run(cmd, capture_output=True, timeout=timeout)
    out = proc.stdout.decode("utf-8", "replace")
    err = proc.stderr.decode("utf-8", "replace")
    if check and proc.returncode != 0:
        raise RuntimeError(f"adb failed ({proc.returncode}): {' '.join(cmd)}\nstdout: {out}\nstderr: {err}")
    return proc.returncode, out.strip(), err.strip()


def emulator_running(sdk):
    rc, out, _ = adb_cmd(sdk, "devices", serial=None, check=False)
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[0] == SERIAL and parts[1] == "device":
            return True
    return False


def ensure_avd_files(sdk, sysimg_rel=r"system-images\android-35\google_apis\x86_64"):
    sysimg_abs = os.path.join(sdk, sysimg_rel)
    if not os.path.isdir(sysimg_abs):
        raise SystemExit(f"System image not found: {sysimg_abs}")
    os.makedirs(AVD_HOME, exist_ok=True)
    avd_dir = os.path.join(AVD_HOME, f"{AVD_NAME}.avd")
    os.makedirs(avd_dir, exist_ok=True)

    ini_path = os.path.join(AVD_HOME, f"{AVD_NAME}.ini")
    with open(ini_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(
            f"avd.ini.encoding=UTF-8\n"
            f"path={avd_dir}\n"
            f"path.rel=avd\\{AVD_NAME}.avd\n"
            f"target=android-35\n"
        )

    config_path = os.path.join(avd_dir, "config.ini")
    config = f"""AvdId={AVD_NAME}
PlayStore.enabled=no
abi.type=x86_64
avd.ini.displayname={AVD_NAME}
avd.ini.encoding=UTF-8
disk.cachePartition=yes
disk.cachePartition.size=66MB
disk.dataPartition.size=8G
fastboot.forceChosenSnapshotBoot=no
fastboot.forceColdBoot=no
fastboot.forceFastBoot=yes
firstboot.bootFromDownloadableSnapshot=no
firstboot.bootFromLocalSnapshot=yes
firstboot.saveToLocalSnapshot=no
hw.accelerometer=no
hw.arc=false
hw.audioInput=no
hw.audioOutput=no
hw.battery=yes
hw.camera.back=none
hw.camera.front=none
hw.cpu.arch=x86_64
hw.cpu.ncore=4
hw.dPad=no
hw.device.manufacturer=NetherLink
hw.device.name=nl_win_runtime
hw.gps=no
hw.gpu.enabled=yes
hw.gpu.mode=auto
hw.gsmModem=no
hw.initialOrientation=landscape
hw.keyboard=yes
hw.lcd.density=240
hw.lcd.depth=32
hw.lcd.height=720
hw.lcd.width=1280
hw.lcd.vsync=60
hw.mainKeys=no
hw.ramSize=4096
hw.rotaryInput=no
hw.screen=multi-touch
hw.sdCard=no
hw.sensors.orientation=no
hw.sensors.proximity=no
hw.trackBall=no
hw.useext4=yes
image.sysdir.1={sysimg_rel}\\
runtime.network.latency=none
runtime.network.speed=full
showDeviceFrame=no
tag.display=Google APIs
tag.id=google_apis
target=android-35
userdata.useQcow2=yes
vm.heapSize=512
"""
    with open(config_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(config)
    return avd_dir


def ensure_daemon(nlk, token):
    os.makedirs(NLK_HOME, exist_ok=True)
    trusted_path = os.path.join(NLK_HOME, "trusted.json")
    existing = []
    if os.path.isfile(trusted_path):
        try:
            with open(trusted_path, "r", encoding="utf-8") as f:
                existing = json.load(f)
        except Exception:
            existing = []
    if not any(isinstance(x, dict) and x.get("token") == token for x in existing):
        existing.append({"token": token, "device_id": "", "name": "WinRuntime"})
        with open(trusted_path, "w", encoding="utf-8") as f:
            json.dump(existing, f, indent=2)

    st = run_nlk(nlk, "daemon", "status", timeout=10)
    if st.get("ok") and st.get("data", {}).get("running"):
        return

    log_path = os.path.join(RUNTIME_DIR, "daemon-proc.log")
    log_file = open(log_path, "ab")
    creationflags = subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.DETACHED_PROCESS
    subprocess.Popen(
        [nlk, "daemon", "run"],
        env=nlk_env(),
        stdout=log_file,
        stderr=log_file,
        stdin=subprocess.DEVNULL,
        creationflags=creationflags,
    )
    deadline = time.time() + 15
    while time.time() < deadline:
        st = run_nlk(nlk, "daemon", "status", timeout=5)
        if st.get("ok") and st.get("data", {}).get("running"):
            return
        time.sleep(0.3)
    raise RuntimeError("Failed to start isolated nlk daemon")


def start_emulator(sdk, gpu_mode, headless=True, snapshot=None, cold=False):
    emu = os.path.join(sdk, "emulator", "emulator.exe")
    env = dict(os.environ)
    env["ANDROID_AVD_HOME"] = AVD_HOME
    cmd = [
        emu,
        "-avd", AVD_NAME,
        "-port", str(CONSOLE_PORT),
        "-accel", "auto",
        "-gpu", gpu_mode,
        "-no-boot-anim",
        "-no-audio",
        "-no-metrics",
        "-no-snapshot-save",
    ]
    if headless:
        cmd.append("-no-window")
    if cold or not snapshot:
        cmd.append("-no-snapshot-load")
    else:
        cmd += ["-snapshot", snapshot]

    os.makedirs(RUNTIME_DIR, exist_ok=True)
    log_path = os.path.join(RUNTIME_DIR, "emulator.log")
    log_f = open(log_path, "wb")
    creationflags = subprocess.CREATE_NEW_PROCESS_GROUP
    if headless:
        creationflags |= subprocess.CREATE_NO_WINDOW
    proc = subprocess.Popen(
        cmd,
        env=env,
        stdout=log_f,
        stderr=log_f,
        stdin=subprocess.DEVNULL,
        creationflags=creationflags,
    )
    return proc, cmd


def wait_boot_complete(sdk, proc=None, timeout=180):
    t0 = time.perf_counter()
    deadline = time.time() + timeout
    while time.time() < deadline:
        if proc is not None and proc.poll() is not None:
            raise RuntimeError(f"Emulator exited prematurely with code {proc.returncode}. See {RUNTIME_DIR}\\emulator.log")
        if emulator_running(sdk):
            rc, out, _ = adb_cmd(sdk, "shell", "getprop", "sys.boot_completed", check=False, timeout=10)
            if rc == 0 and out.strip() == "1":
                return round(time.perf_counter() - t0, 2)
        time.sleep(1.0)
    raise TimeoutError(f"Timed out waiting for Android boot ({timeout}s)")


def stop_emulator(sdk):
    if emulator_running(sdk):
        adb_cmd(sdk, "emu", "kill", check=False, timeout=15)
        deadline = time.time() + 20
        while time.time() < deadline:
            if not emulator_running(sdk):
                break
            time.sleep(0.5)


def collect_guest_audit(sdk):
    """在已启动的 guest 中采集分区、libndk_translation 与系统占用实测数据。"""
    def sh(cmd):
        rc, out, _ = adb_cmd(sdk, "shell", cmd, check=False, timeout=30)
        return out if rc == 0 else ""

    df_out = sh("df -h /system /system_ext /product /vendor /data 2>/dev/null")
    ndk_files = sh("find /system /system_ext /vendor /product -name '*ndk_translation*' -o -name '*houdini*' 2>/dev/null | xargs -r ls -l 2>/dev/null")
    ndk_du = sh("find /system /system_ext /vendor /product -name '*ndk_translation*' 2>/dev/null | xargs -r du -ck 2>/dev/null | tail -n 1")
    top_product = sh("du -sk /product/* /product/app/* /product/priv-app/* 2>/dev/null | sort -rn | head -n 20")
    top_system = sh("du -sk /system/* 2>/dev/null | sort -rn | head -n 15")
    props = sh("getprop ro.product.cpu.abilist; getprop ro.dalvik.vm.native.bridge; getprop ro.hardware.egl; getprop ro.hardware.vulkan; getprop debug.hwui.renderer")
    gl_info = sh("dumpsys SurfaceFlinger | grep -E 'GLES:|Vulkan|Display' | head -n 15")
    return {
        "df": df_out,
        "props": props,
        "surfaceflinger": gl_info,
        "ndk_translation_total_kb": ndk_du,
        "ndk_translation_files": ndk_files.splitlines(),
        "top_system_kb": top_system.splitlines(),
        "top_product_kb": top_product.splitlines(),
    }


def collect_host_audit(sdk):
    """审计宿主机 VMM / gfxstream / 镜像体积。"""
    emu_dir = os.path.join(sdk, "emulator")
    sysimg_dir = os.path.join(sdk, "system-images", "android-35", "google_apis", "x86_64")

    def file_mb(path):
        return round(os.path.getsize(path) / 1048576, 2) if os.path.isfile(path) else None

    core_host_files = {
        "qemu-system-x86_64-headless.exe": os.path.join(emu_dir, "qemu", "windows-x86_64", "qemu-system-x86_64-headless.exe"),
        "qemu-system-x86_64.exe": os.path.join(emu_dir, "qemu", "windows-x86_64", "qemu-system-x86_64.exe"),
        "emulator.exe": os.path.join(emu_dir, "emulator.exe"),
        "libgfxstream_backend.dll": os.path.join(emu_dir, "lib64", "libgfxstream_backend.dll"),
        "libandroid-emu-shared.dll": os.path.join(emu_dir, "lib64", "libandroid-emu-shared.dll"),
        "libshadertranslator.dll": os.path.join(emu_dir, "lib64", "libshadertranslator.dll"),
        "angle_libGLESv2.dll": os.path.join(emu_dir, "lib64", "gles_angle", "libGLESv2.dll"),
        "angle_libEGL.dll": os.path.join(emu_dir, "lib64", "gles_angle", "libEGL.dll"),
        "d3dcompiler_47.dll": os.path.join(emu_dir, "lib64", "gles_angle", "d3dcompiler_47.dll"),
    }
    sysimg_files = {
        name: file_mb(os.path.join(sysimg_dir, name))
        for name in ("kernel-ranchu", "ramdisk.img", "system.img", "vendor.img", "encryptionkey.img")
    }
    # 解析 system.img 内 super 动态分区
    super_parts = {}
    sys_path = os.path.join(sysimg_dir, "system.img")
    if os.path.isfile(sys_path):
        super_off = 2097152
        with open(sys_path, "rb") as f:
            f.seek(super_off + 12288)
            hdr = f.read(256)
            if struct.unpack_from("<I", hdr, 0)[0] == 0x414C5030:
                hdr_sz = struct.unpack_from("<I", hdr, 8)[0]
                tbl_sz = struct.unpack_from("<I", hdr, 44)[0]
                p_off, p_num, p_esz = struct.unpack_from("<III", hdr, 80)
                e_off, e_num, e_esz = struct.unpack_from("<III", hdr, 92)
                f.seek(super_off + 12288 + hdr_sz)
                tbl = f.read(tbl_sz)
                extents = [struct.unpack_from("<QIQI", tbl, e_off + i * e_esz) for i in range(e_num)]
                for i in range(p_num):
                    base = p_off + i * p_esz
                    name = tbl[base:base + 36].split(b"\x00", 1)[0].decode()
                    _, first_ext, num_ext, _ = struct.unpack_from("<IIII", tbl, base + 36)
                    tot = sum(extents[first_ext + j][0] * 512 for j in range(num_ext))
                    super_parts[name] = round(tot / 1048576, 1)

    return {
        "core_host_binaries_mb": {k: file_mb(v) for k, v in core_host_files.items()},
        "system_image_files_mb": sysimg_files,
        "super_logical_partitions_mb": super_parts,
    }


def analyze_png_non_blank(path):
    """无需 Pillow，纯标准库解码 PNG 采样像素方差，验证截图不是纯黑/纯白。"""
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        return {"valid_png": False, "size_bytes": len(data)}
    pos = 8
    width = height = bit_depth = color_type = 0
    idat = bytearray()
    while pos < len(data):
        length = struct.unpack_from(">I", data, pos)[0]
        ctype = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            width, height, bit_depth, color_type = struct.unpack_from(">IIBB", chunk, 0)
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    raw = zlib.decompress(bytes(idat))
    bpp = {2: 3, 6: 4}.get(color_type, 4)
    stride = width * bpp
    # 还原部分行用于统计颜色分布（支持 PNG filter 0/1/2/3/4）
    prev = bytearray(stride)
    samples = []
    step_y = max(1, height // 32)
    step_x = max(1, width // 32)
    offset = 0
    for y in range(height):
        flt = raw[offset]
        offset += 1
        row = bytearray(raw[offset:offset + stride])
        offset += stride
        if flt == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif flt == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif flt == 3:
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((left + prev[i]) >> 1)) & 0xFF
        elif flt == 4:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                row[i] = (row[i] + pr) & 0xFF
        prev = row
        if y % step_y == 0:
            for x in range(0, width, step_x):
                px = x * bpp
                samples.append((row[px], row[px + 1], row[px + 2]))
    unique_colors = len(set(samples))
    mean_luma = round(sum(0.299 * r + 0.587 * g + 0.114 * b for r, g, b in samples) / max(1, len(samples)), 1)
    return {
        "valid_png": True,
        "width": width,
        "height": height,
        "size_bytes": len(data),
        "sampled_pixels": len(samples),
        "unique_colors_sampled": unique_colors,
        "mean_luma": mean_luma,
        "looks_rendered": unique_colors >= 20 and 5.0 <= mean_luma <= 250.0,
    }


def adb_root_am(sdk, *am_args, check=True):
    """以 root 身份调用 am（AgentService 为 non-exported，需 uid 0）。"""
    return adb_cmd(sdk, "shell", "su", "0", "am", *am_args, check=check)


def wait_agent_status(nlk, timeout=20):
    """等待 agent 在线并成功返回 agent.status（容忍刚连接时的短瞬重连替换）。"""
    deadline = time.time() + timeout
    last = {}
    while time.time() < deadline:
        res = run_nlk(nlk, "call", "agent.status", timeout=15)
        if res.get("_exit") == 0 and (res.get("data", {}).get("state") or {}).get("runtime"):
            return res
        last = res
        time.sleep(0.5)
    raise RuntimeError(f"Runtime not detected by agent: {json.dumps(last, ensure_ascii=False)}")


def cmd_init(args):
    sdk = find_sdk()
    nlk = find_nlk()
    dev_apk = find_dev_apk()
    nl_apk = find_nl_apk()

    print(f"[init] SDK={sdk}")
    print(f"[init] nlk={nlk}")
    print(f"[init] dev_apk={dev_apk}")
    print(f"[init] nl_apk={nl_apk}")
    print(f"[init] gpu={args.gpu}, headless={not args.window}")

    stop_emulator(sdk)
    avd_dir = ensure_avd_files(sdk)

    state = load_state()
    token = state.get("token") or secrets.token_hex(16)
    state.update({
        "avd_dir": avd_dir,
        "gpu": args.gpu,
        "token": token,
        "snapshot": SNAPSHOT_NAME,
        "dev_apk": dev_apk,
        "nl_apk": nl_apk,
    })
    save_state(state)

    ensure_daemon(nlk, token)

    print("[init] Cold-booting isolated Android runtime...")
    proc, cmd = start_emulator(sdk, gpu_mode=args.gpu, headless=not args.window, cold=True)
    cold_boot_s = wait_boot_complete(sdk, proc=proc, timeout=240)
    print(f"[init] Cold boot completed in {cold_boot_s}s")

    # 系统设置：禁锁屏、常亮、关动画
    adb_cmd(sdk, "shell", "settings", "put", "global", "window_animation_scale", "0", check=False)
    adb_cmd(sdk, "shell", "settings", "put", "global", "transition_animation_scale", "0", check=False)
    adb_cmd(sdk, "shell", "settings", "put", "global", "animator_duration_scale", "0", check=False)
    adb_cmd(sdk, "shell", "settings", "put", "system", "screen_off_timeout", "2147483647", check=False)
    adb_cmd(sdk, "shell", "svc", "power", "stayon", "true", check=False)
    adb_cmd(sdk, "shell", "locksettings", "set-disabled", "true", check=False)
    adb_cmd(sdk, "shell", "wm", "dismiss-keyguard", check=False)
    # 锁定横屏
    adb_cmd(sdk, "shell", "settings", "put", "system", "accelerometer_rotation", "0", check=False)
    adb_cmd(sdk, "shell", "settings", "put", "system", "user_rotation", "1", check=False)

    # 检查/安装 dev APK 与 NetherLink APK
    _, pkg_list, _ = adb_cmd(sdk, "shell", "pm", "list", "packages")
    if f"package:{PACKAGE_DEV}" not in pkg_list or args.reinstall:
        print(f"[init] Installing {os.path.basename(dev_apk)} (large APK, please wait)...")
        t0 = time.perf_counter()
        adb_cmd(sdk, "install", "-r", "-g", dev_apk, timeout=600)
        print(f"[init] dev APK installed in {round(time.perf_counter() - t0, 1)}s")
    else:
        print("[init] dev APK already installed")

    print(f"[init] Installing {os.path.basename(nl_apk)}...")
    adb_cmd(sdk, "install", "-r", "-g", nl_apk, timeout=180)

    # 授予 NetherLink 就绪权限（悬浮窗 + 电池白名单 + 通知）
    adb_cmd(sdk, "shell", "appops", "set", PACKAGE_NL, "SYSTEM_ALERT_WINDOW", "allow")
    adb_cmd(sdk, "shell", "dumpsys", "deviceidle", "whitelist", f"+{PACKAGE_NL}", check=False)
    adb_cmd(sdk, "shell", "pm", "grant", PACKAGE_NL, "android.permission.POST_NOTIFICATIONS", check=False)
    # 建立回环反向隧道（AgentController.withUsbFirst 会优先拨号 127.0.0.1:47199，不依赖虚拟 Wi-Fi）
    adb_cmd(sdk, "reverse", f"tcp:{DAEMON_PORT}", f"tcp:{DAEMON_PORT}", check=False)

    # 启动 AgentService 并直连隔离 daemon
    rc, out, err = adb_root_am(
        sdk, "start-foreground-service",
        "-n", f"{PACKAGE_NL}/.agent.AgentService",
        "-a", "dev.netherlink.agent.CONNECT_PC",
        "--es", "endpoint", GUEST_ENDPOINT,
        "--es", "token", token,
    )
    print(f"[init] start-foreground-service -> {out} {err}".strip())

    print("[init] Waiting for agent to connect to isolated nlk daemon...")
    waited = run_nlk(nlk, "wait", "device", "--timeout", "45", timeout=60)
    if waited.get("_exit") != 0:
        _, lc, _ = adb_cmd(sdk, "shell", "logcat", "-d", "-t", "60", "-s", "NetherLink", "AndroidRuntime", "ActivityManager", check=False)
        raise RuntimeError(f"Agent failed to connect to daemon: {json.dumps(waited, ensure_ascii=False)}\n--- logcat ---\n{lc}")

    # 直接向 agent 查询 runtime 信息并自动写入 onboarding-done 与 runtime-confirmation.txt
    st = wait_agent_status(nlk, timeout=20)
    runtime_info = (st.get("data", {}).get("state") or {}).get("runtime") or {}
    vcode = runtime_info.get("version_code")
    sha = runtime_info.get("signer") or runtime_info.get("signer_sha256")
    print(f"[init] Auto-confirming runtime {PACKAGE_DEV} versionCode={vcode}")
    adb_cmd(
        sdk, "shell",
        f"run-as {PACKAGE_NL} sh -c \"mkdir -p files && touch files/onboarding-done && printf '%s\\n%s\\n' '{vcode}' '{sha}' > files/runtime-confirmation.txt\"",
    )
    # 重启 agent 进程刷新 runtime 缓存并确认状态
    adb_cmd(sdk, "shell", "am", "force-stop", PACKAGE_NL, check=False)
    adb_root_am(
        sdk, "start-foreground-service",
        "-n", f"{PACKAGE_NL}/.agent.AgentService",
        "-a", "dev.netherlink.agent.START",
    )
    waited2 = run_nlk(nlk, "wait", "device", "--timeout", "30", timeout=40)
    if waited2.get("_exit") != 0:
        raise RuntimeError(f"Agent failed to reconnect after confirm: {json.dumps(waited2, ensure_ascii=False)}")
    time.sleep(1.0)

    # 采集镜像与 guest 审计信息
    print("[init] Collecting guest & host audit metrics...")
    audit_data = {
        "host": collect_host_audit(sdk),
        "guest": collect_guest_audit(sdk),
        "cold_boot_seconds": cold_boot_s,
        "gpu_mode": args.gpu,
        "headless": not args.window,
    }
    audit_path = os.path.join(RUNTIME_DIR, "audit.json")
    with open(audit_path, "w", encoding="utf-8") as f:
        json.dump(audit_data, f, indent=2, ensure_ascii=False)
    print(f"[init] Audit written to {audit_path}")

    # 确认就绪后保存 Quick Boot Snapshot
    st = wait_agent_status(nlk, timeout=20)
    print(f"[init] Agent readiness before snapshot: {json.dumps((st.get('data', {}).get('state') or {}).get('readiness'), ensure_ascii=False)}")

    print(f"[init] Saving snapshot '{SNAPSHOT_NAME}'...")
    t0 = time.perf_counter()
    rc, out, err = adb_cmd(sdk, "emu", "avd", "snapshot", "save", SNAPSHOT_NAME, timeout=120)
    snap_s = round(time.perf_counter() - t0, 2)
    print(f"[init] Snapshot saved in {snap_s}s: {out}")

    state["cold_boot_seconds"] = cold_boot_s
    state["snapshot_save_seconds"] = snap_s
    save_state(state)

    if not args.keep_running:
        print("[init] Stopping runtime cleanly...")
        stop_emulator(sdk)
    print("[init] Done.")


def cmd_up(args):
    sdk = find_sdk()
    nlk = find_nlk()
    state = load_state()
    if not state.get("token"):
        raise SystemExit("Runtime not initialized. Run 'init' first.")

    gpu_mode = args.gpu or state.get("gpu", "angle_indirect")
    ensure_daemon(nlk, state["token"])

    if emulator_running(sdk):
        print("[up] Emulator already running.")
    else:
        snap = None if args.cold else state.get("snapshot", SNAPSHOT_NAME)
        t0 = time.perf_counter()
        proc, _ = start_emulator(sdk, gpu_mode=gpu_mode, headless=not args.window, snapshot=snap, cold=args.cold)
        boot_s = wait_boot_complete(sdk, proc=proc, timeout=180)
        adb_cmd(sdk, "reverse", f"tcp:{DAEMON_PORT}", f"tcp:{DAEMON_PORT}", check=False)
        # 恢复快照后先看 agent 是否自动重连，否则用 START/CONNECT_PC 唤醒
        waited = run_nlk(nlk, "wait", "device", "--timeout", "4", timeout=10)
        if waited.get("_exit") != 0:
            adb_root_am(
                sdk, "start-foreground-service",
                "-n", f"{PACKAGE_NL}/.agent.AgentService",
                "-a", "dev.netherlink.agent.CONNECT_PC",
                "--es", "endpoint", GUEST_ENDPOINT,
                "--es", "token", state["token"],
                check=False,
            )
            waited = run_nlk(nlk, "wait", "device", "--timeout", "45", timeout=60)
        total_s = round(time.perf_counter() - t0, 2)
        if waited.get("_exit") != 0:
            raise RuntimeError(f"Agent did not come online after resume: {json.dumps(waited, ensure_ascii=False)}")
        wait_agent_status(nlk, timeout=15)
        print(f"[up] Ready in {total_s}s (boot/resume={boot_s}s, mode={'cold' if args.cold else 'snapshot'}, gpu={gpu_mode}, headless={not args.window})")
        state["last_resume_seconds"] = total_s
        state["last_boot_seconds"] = boot_s
        save_state(state)


def cmd_down(args):
    sdk = find_sdk()
    nlk = find_nlk()
    stop_emulator(sdk)
    run_nlk(nlk, "daemon", "stop", timeout=15)
    print("[down] Runtime and isolated daemon stopped.")


def cmd_audit(args):
    sdk = find_sdk()
    data = {"host": collect_host_audit(sdk)}
    if emulator_running(sdk):
        data["guest"] = collect_guest_audit(sdk)
    out_path = os.path.join(RUNTIME_DIR, "audit.json")
    os.makedirs(RUNTIME_DIR, exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2, ensure_ascii=False)
    print(json.dumps(data, indent=2, ensure_ascii=False))


def cmd_smoke(args):
    sdk = find_sdk()
    nlk = find_nlk()
    state = load_state()
    if not state.get("token"):
        raise SystemExit("Runtime not initialized. Run 'init' first.")

    report = {
        "gpu_mode": state.get("gpu"),
        "cold_boot_seconds": state.get("cold_boot_seconds"),
        "last_resume_seconds": state.get("last_resume_seconds"),
        "steps": {},
    }

    st = run_nlk(nlk, "status", timeout=20)
    report["steps"]["status_before"] = {"exit": st["_exit"], "seconds": st["_seconds"], "readiness": st.get("data", {}).get("readiness")}
    if st["_exit"] != 0:
        raise RuntimeError(f"nlk status failed: {json.dumps(st, ensure_ascii=False)}")

    world = args.world
    run_nlk(nlk, "stop", "--timeout", "30", timeout=40)
    worlds = run_nlk(nlk, "world", "list", timeout=20).get("data", {}).get("worlds", [])
    if not any(w.get("id") == world for w in worlds):
        created = run_nlk(nlk, "world", "create", world, "--name", "WinRuntime Spike", "--type", "flat", "--mode", "creative", timeout=30)
        report["steps"]["world_create"] = {"exit": created["_exit"], "seconds": created["_seconds"]}

    print(f"[smoke] Launching NetEase MC dev into world '{world}'...")
    launched = run_nlk(nlk, "launch", "--world", world, "--timeout", "180", timeout=210)
    report["steps"]["launch"] = {
        "exit": launched["_exit"],
        "seconds": launched["_seconds"],
        "phase": launched.get("data", {}).get("phase"),
        "world_epoch": launched.get("data", {}).get("world_epoch"),
        "error": launched.get("error"),
    }
    print(f"[smoke] launch -> exit={launched['_exit']} in {launched['_seconds']}s, phase={launched.get('data', {}).get('phase')}")
    if launched["_exit"] != 0:
        report_path = os.path.join(RUNTIME_DIR, "smoke-report.json")
        with open(report_path, "w", encoding="utf-8") as f:
            json.dump(report, f, indent=2, ensure_ascii=False)
        raise RuntimeError(f"launch failed: {json.dumps(launched, ensure_ascii=False)}")

    # 双端 Python 执行测试
    c_exec = run_nlk(nlk, "exec", "--side", "client", "-c", "import mod.client.extraClientApi as c; _result = c.GetLevelId()", timeout=30)
    s_exec = run_nlk(nlk, "exec", "--side", "server", "-c", "import mod.server.extraServerApi as s; _result = {'level': s.GetLevelId(), 'players': s.GetPlayerList()}", timeout=30)
    report["steps"]["exec_client"] = {"exit": c_exec["_exit"], "seconds": c_exec["_seconds"], "value": c_exec.get("data", {}).get("value"), "queued_ms": c_exec.get("data", {}).get("queued_ms")}
    report["steps"]["exec_server"] = {"exit": s_exec["_exit"], "seconds": s_exec["_seconds"], "value": s_exec.get("data", {}).get("value"), "queued_ms": s_exec.get("data", {}).get("queued_ms")}
    print(f"[smoke] client exec={c_exec.get('data', {}).get('value')} ({c_exec['_seconds']}s), server exec={s_exec.get('data', {}).get('value')} ({s_exec['_seconds']}s)")

    # 测量实际客户端帧率/tick 与服务端 TPS（使用引擎原生的 3 参数 notify 与 OnScriptTickServer）
    client_tps_code = (
        "import time, notify\n"
        "class _NlTickProbe(object):\n"
        "    def __init__(self):\n"
        "        self.n = 0\n"
        "        self.t0 = time.time()\n"
        "    def on_tick(self, *a):\n"
        "        self.n += 1\n"
        "_nl_probe = _NlTickProbe()\n"
        "notify.register_handle('on_tick_update', _nl_probe, _nl_probe.on_tick)\n"
        "_result = _nl_probe.t0\n"
    )
    server_tps_code = (
        "import time\n"
        "import common.eventUtil as eu\n"
        "class _NlSrvTickProbe(object):\n"
        "    def __init__(self):\n"
        "        self.n = 0\n"
        "        self.t0 = time.time()\n"
        "    def on_tick(self, *a):\n"
        "        self.n += 1\n"
        "_nl_srv_probe = _NlSrvTickProbe()\n"
        "eu.instance.ListenForEngineServer('OnScriptTickServer', _nl_srv_probe, _nl_srv_probe.on_tick)\n"
        "_result = _nl_srv_probe.t0\n"
    )
    run_nlk(nlk, "exec", "--side", "client", "-c", client_tps_code, timeout=30)
    run_nlk(nlk, "exec", "--side", "server", "-c", server_tps_code, timeout=30)
    time.sleep(3.0)
    c_tps = run_nlk(
        nlk, "exec", "--side", "client", "-c",
        "import time; dt = time.time() - _nl_probe.t0; _result = {'ticks': _nl_probe.n, 'dt': round(dt, 3), 'hz': round(_nl_probe.n/max(dt, 0.001), 2)}",
        timeout=30,
    )
    s_tps = run_nlk(
        nlk, "exec", "--side", "server", "-c",
        "import time; dt = time.time() - _nl_srv_probe.t0; _result = {'ticks': _nl_srv_probe.n, 'dt': round(dt, 3), 'tps': round(_nl_srv_probe.n/max(dt, 0.001), 2)}",
        timeout=30,
    )
    report["steps"]["client_tick_sample"] = c_tps.get("data", {}).get("value")
    report["steps"]["server_tps_sample"] = s_tps.get("data", {}).get("value")
    print(f"[smoke] client tick={report['steps']['client_tick_sample']}, server TPS={report['steps']['server_tps_sample']}")

    # 截取游戏画面并校验非黑屏
    shot_path = os.path.join(RUNTIME_DIR, "smoke-shot.png")
    shot = run_nlk(nlk, "shot", "-o", shot_path, "--format", "png", "--max-edge", "1280", timeout=30)
    png_stats = analyze_png_non_blank(shot_path) if shot["_exit"] == 0 and os.path.isfile(shot_path) else {"valid_png": False}
    report["steps"]["shot"] = {
        "exit": shot["_exit"],
        "seconds": shot["_seconds"],
        "path": shot_path,
        "png_stats": png_stats,
        "error": shot.get("error"),
    }
    print(f"[smoke] shot -> exit={shot['_exit']} ({shot['_seconds']}s), stats={png_stats}")

    # 采样一段内存/CPU 占用（guest 内游戏进程 RSS）
    _, ps_out, _ = adb_cmd(sdk, "shell", "ps -A -o PID,RSS,NAME | grep -E 'netherlink|surfaceflinger|system_server'", check=False)
    report["guest_processes_kb"] = ps_out.splitlines()

    if not args.keep_game:
        stopped = run_nlk(nlk, "stop", "--timeout", "30", timeout=40)
        report["steps"]["stop"] = {"exit": stopped["_exit"], "seconds": stopped["_seconds"], "phase": stopped.get("data", {}).get("phase")}

    report_path = os.path.join(RUNTIME_DIR, "smoke-report.json")
    with open(report_path, "w", encoding="utf-8") as f:
        json.dump(report, f, indent=2, ensure_ascii=False)
    print(f"[smoke] Report saved to {report_path}")


def cmd_verify(args):
    """单会话端到端验证：从快照无头恢复 -> 完整冒烟测试 -> 优雅停止。"""
    try:
        cmd_up(args)
        cmd_smoke(args)
    finally:
        cmd_down(args)


def main():
    parser = argparse.ArgumentParser(description="NetherLink Windows Local Android Runtime Spike")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_init = sub.add_parser("init", help="Create isolated AVD, install APKs, auto-connect nlk, save snapshot")
    p_init.add_argument("--gpu", default="host", choices=["host", "angle_indirect", "swiftshader_indirect"])
    p_init.add_argument("--window", action="store_true", help="Show emulator window instead of headless")
    p_init.add_argument("--reinstall", action="store_true", help="Force reinstall dev APK")
    p_init.add_argument("--keep-running", action="store_true", help="Do not stop emulator after saving snapshot")

    p_up = sub.add_parser("up", help="Start isolated daemon and resume runtime from snapshot")
    p_up.add_argument("--gpu", default=None, choices=["host", "angle_indirect", "swiftshader_indirect"])
    p_up.add_argument("--window", action="store_true")
    p_up.add_argument("--cold", action="store_true")

    sub.add_parser("down", help="Stop runtime and isolated daemon")
    sub.add_parser("audit", help="Audit host binaries and guest image footprint")

    p_smoke = sub.add_parser("smoke", help="Run end-to-end launch/exec/TPS/shot verification via nlk")
    p_smoke.add_argument("--world", default="nl_win_spike")
    p_smoke.add_argument("--keep-game", action="store_true")

    p_verify = sub.add_parser("verify", help="Resume from snapshot, run full smoke test, then shut down")
    p_verify.add_argument("--gpu", default=None, choices=["host", "angle_indirect", "swiftshader_indirect"])
    p_verify.add_argument("--window", action="store_true")
    p_verify.add_argument("--cold", action="store_true")
    p_verify.add_argument("--world", default="nl_win_spike")
    p_verify.add_argument("--keep-game", action="store_true")

    args = parser.parse_args()
    {"init": cmd_init, "up": cmd_up, "down": cmd_down, "audit": cmd_audit, "smoke": cmd_smoke, "verify": cmd_verify}[args.cmd](args)


if __name__ == "__main__":
    main()
