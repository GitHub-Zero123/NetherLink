"""JNI invocation / native interface slots used by the two target APKs."""

import json
import secrets
import struct
import uuid

from .adapters import MissingAdapter
from .arm64 import UC_ARM64_REG_S0, UC_ARM64_REG_X0
from .assets import asset_path, install
from .offline import CALLBACK
from .package_info import package_hash

MAIN = "com/mojang/minecraftpe/MainActivity"
KEY_EVENT = "android/view/KeyEvent"
GAME_ACTIVITY = "com/google/androidgamesdk/GameActivity"
HTTP_REQUEST = "com/xbox/httpclient/HttpClientRequest"
HTTP_FAILED = "Java_com_xbox_httpclient_HttpClientRequest_OnRequestFailed"
HARDWARE = "com/mojang/minecraftpe/HardwareInformation"
BATTERY = "com/mojang/minecraftpe/BatteryMonitor"
THERMAL = "com/mojang/minecraftpe/ThermalMonitor"
STRING = "()Ljava/lang/String;"
MODEL = "NetherLink Win64"

# Class and method lookup is symbolic. Invocation is strict: no universal null/zero stub.
MAIN_STRINGS = {
    "getInternalStoragePath": "/data",  # getDataDir(), parent of getFilesDir()
    "getExternalStoragePath": "/sdcard/files",
    "getFilesStoragePath": "/data/files",
    "getFileSharingStoragePath": "/sdcard/files",
    "getGalleryPath": "/sdcard/Pictures",
    "getDeviceModel": MODEL,
    "getSysLanguage": "zh_CN",
    "getOSName": "android",
    "getOSVersion": "15",
    # No distribution SDK or logged-in channel in this offline process.
    "getAppChannel": "",
    "getChannel": "",
    "getMacAddress": "",  # no guest network interface
    "getMachineCode": "",  # no host identifier
    "getUnisdkVer": "",
    "getNetworkISP": "",
    "getCpuFreq": "0",
    "getCpuName": "AArch64",
    "getIMEI": "",  # no telephony device
    "getFirstDeviceId": "",
    "getTimeZone": "UTC",
    "getLegacyDeviceID": "",
}
CPU_STRINGS = {
    "getDeviceModelName": MODEL,
    "getRawModelName": MODEL,
    "getCPUType": "arm64-v8a",
    "getCPUName": "AArch64",
    "getCPUFeatures": "fp asimd",
    "getSerialNumber": "unknown",
    "getBoard": "netherlink",
}
MAIN_INTS = {
    "getCaretPosition": 0,  # no active input field
    "getLogoStep": 3,  # No Java splash view; final state set by MainActivity$10.
    "getAndroidVersion": 35,
    "getDisplayWidth": 1280,
    "getDisplayHeight": 720,
    "getScreenWidth": 1280,
    "getScreenHeight": 720,
    "getPlatformDpi": 160,
    "getOrientation": 0,  # Display.getOrientation(): unrotated landscape surface
    "getDensityDpi": 160,
}
CPU_INTS = {"getCPUBits": 64, "getNumCores": 1, "getPerformanceCoreCount": 1, "getNumClusters": 1}


class Jni:
    key_event = None

    def __init__(self, host):
        self.host = host
        self.loader = host.alloc(8)
        self.activity = host.alloc(8)
        self.assets = host.alloc(8)
        self.config = host.alloc(8)
        self.hardware = host.alloc(8)
        self.secure_id = secrets.token_hex(8)
        self.battery = host.alloc(8)
        self.thermal = host.alloc(8)
        self.cache = host.alloc(8)
        self.objects = {
            self.activity: MAIN,
            self.assets: "android/content/res/AssetManager",
            self.config: "android/content/res/Configuration",
            self.hardware: HARDWARE,
            self.battery: BATTERY,
            self.thermal: THERMAL,
            self.cache: "java/io/File",
            self.loader: "java/lang/ClassLoader",
        }
        self.singletons = {}
        self.arrays = {}
        self.key_specs = {}
        self.verifiers = {}
        self.verification_results = []
        self.ui_entry = None
        self.http_failed = None
        self.classes = {}
        self.methods = {}
        self.invoked = []
        self.ticks = 0
        self.ready_at = None
        self.launch = None
        self.top_screen = None
        self.natives = {}
        self.fields = {}
        self.strings = {}
        self.vm = host.table("vm", 8)
        self.env = host.table("jni", 233)

    def string(self, value):
        ref = self.host.alloc(8)
        self.strings[ref] = value
        return ref

    def clazz(self, name):
        if name not in self.classes:
            self.classes[name] = self.host.alloc(8)
        return self.classes[name]

    def class_name(self, handle):
        for name, ref in self.classes.items():
            if handle == ref:
                return name
        raise RuntimeError(f"unknown jclass {handle:#x}")

    def escape_event(self, activity, down_ms, *, release):
        """Send just one virtual keyboard event through GameActivity's registered JNI entry."""
        host = self.host
        if host.thread != 1 or host.scheduler.current.wait != ("host", 0) or self.key_event:
            raise RuntimeError("key dispatch requires an idle guest UI thread")
        method = "onKeyUpNative" if release else "onKeyDownNative"
        entry = self.natives[GAME_ACTIVITY, method, "(JLandroid/view/KeyEvent;)Z"]
        handle = host.alloc(8)
        self.objects[handle] = KEY_EVENT
        self.key_event = (
            handle,
            {
                "getAction": int(release),
                "getKeyCode": 111,  # AKEYCODE_ESCAPE
                "getScanCode": 1,  # Linux KEY_ESC
                "getDeviceId": 1,
                "getSource": 0x101,  # AINPUT_SOURCE_KEYBOARD
                "getFlags": 8,
                "getMetaState": 0,
                "getRepeatCount": 0,
                "getUnicodeChar": 0,
                "getDownTime": down_ms,
                "getEventTime": host.scheduler.now // 1_000_000,
            },
        )
        try:
            return bool(host.call(method, entry, self.env, self.activity, activity, handle) & 0xFF)
        finally:
            del self.objects[handle]
            self.key_event = None

    def pause_probe(self):
        if self.host.scheduler.threads[1].wait == ("host", 0):
            self.host.scheduler.pause = True
            self.host.uc.emu_stop()

    def runtime_message(self, message):
        # Only retain the two lifecycle signals. Other messages can contain
        # arbitrary game data and should not be echoed in the probe report.
        try:
            status = json.loads(message)
        except json.JSONDecodeError:
            return
        if not isinstance(status, dict):
            return
        if self.ready_at is None and status.get("native_call_rn") == "event:engineIsReady()":
            self.ready_at = self.ticks
            self.host.logs.append(("MainActivity", "event:engineIsReady()"))
            if self.host.until_ready and self.launch is None:
                self.pause_probe()
        screen = status.get("top_screen")
        if isinstance(screen, str):
            self.top_screen = screen

    def invoke(self, slot, receiver, method_id, args):
        method = next((k for k, v in self.methods.items() if v == method_id), None)
        if not method:
            raise RuntimeError(f"unknown jmethodID {method_id:#x}")
        lookup, owner, name, sig = method
        static = lookup == "jni:113"
        if static != (slot in (115, 130, 142)) or (static and receiver != self.clazz(owner)):
            raise RuntimeError(f"invalid static dispatch for {method}")
        self.invoked.append(method)
        if owner == KEY_EVENT and self.key_event and receiver == self.key_event[0]:
            expected = (53, "()J") if name in ("getDownTime", "getEventTime") else (50, "()I")
            if (slot, sig) == expected and name in self.key_event[1]:
                return self.key_event[1][name]
        if owner == CALLBACK and slot == 62 and self.launch is not None:
            self.launch.complete(self, receiver, name, sig, self.host.varargs(args))
            return 0
        if owner == "java/security/Signature":
            arg = self.host.first_vararg(args)
            if slot == 115 and (name, sig) == (
                "getInstance",
                "(Ljava/lang/String;)Ljava/security/Signature;",
            ):
                from .java_security import Verifier

                if self.strings[arg] != "SHA256withRSA":
                    raise RuntimeError("unsupported Java signature algorithm")
                ref = self.host.alloc(8)
                self.objects[ref] = owner
                self.verifiers[ref] = Verifier()
                return ref
            if slot == 62 and (name, sig) == ("initVerify", "(Ljava/security/PublicKey;)V"):
                self.verifiers[receiver].init_verify(self.key_specs[arg])
                return 0
            if slot == 62 and (name, sig) == ("update", "([B)V"):
                self.verifiers[receiver].update(bytes(self.arrays[arg]))
                return 0
            if slot == 38 and (name, sig) == ("verify", "([B)Z"):
                valid = self.verifiers[receiver].verify(bytes(self.arrays[arg]))
                self.verification_results.append(valid)
                return int(valid)
        if slot == 115 and (owner, name, sig) == ("java/util/Arrays", "copyOfRange", "([BII)[B"):
            argv = self.host.varargs(args)
            data = self.arrays[next(argv)]
            start, end = next(argv) & 0xFFFFFFFF, next(argv) & 0xFFFFFFFF
            if not isinstance(data, bytearray) or start > len(data) or not start <= end <= 16 << 20:
                raise RuntimeError("invalid byte array range")
            ref = self.host.alloc(8)
            self.arrays[ref] = data[start:end].ljust(end - start, b"\0")
            return ref
        if slot == 115 and (owner, name, sig) == (
            "android/util/Base64",
            "decode",
            "(Ljava/lang/String;I)[B",
        ):
            import base64

            argv = self.host.varargs(args)
            raw = self.strings[next(argv)]
            if next(argv) & 0xFFFFFFFF:
                raise RuntimeError("unsupported Base64 flags")
            ref = self.host.alloc(8)
            self.arrays[ref] = bytearray(base64.b64decode("".join(raw.split()), validate=True))
            return ref
        if slot == 115 and (owner, name, sig) == (
            "java/security/KeyFactory",
            "getInstance",
            "(Ljava/lang/String;)Ljava/security/KeyFactory;",
        ):
            algorithm = self.strings[self.host.first_vararg(args)]
            if algorithm != "RSA":
                raise RuntimeError(f"unsupported key factory: {algorithm}")
            ref = self.host.alloc(8)
            self.objects[ref] = owner
            return ref
        if slot == 35 and (owner, name, sig) == (
            "java/security/KeyFactory",
            "generatePublic",
            "(Ljava/security/spec/KeySpec;)Ljava/security/PublicKey;",
        ):
            from asn1crypto.keys import PublicKeyInfo

            spec = self.key_specs[self.host.first_vararg(args)]
            if PublicKeyInfo.load(spec, strict=True).algorithm != "rsa":
                raise RuntimeError("expected RSA public key")
            ref = self.host.alloc(8)
            self.objects[ref] = "java/security/PublicKey"
            self.key_specs[ref] = spec
            return ref
        if slot == 62 and owner == HTTP_REQUEST and self.objects.get(receiver) == owner:
            # Offline transport. Do not retain URLs, headers or request bodies.
            if (name, sig) in (
                ("setHttpUrl", "(Ljava/lang/String;)V"),
                ("setHttpHeader", "(Ljava/lang/String;Ljava/lang/String;)V"),
                ("setHttpMethodAndBody", "(Ljava/lang/String;JLjava/lang/String;J)V"),
            ):
                return 0
            if (name, sig) == ("doRequestAsync", "(J)V") and self.http_failed:
                source = self.host.first_vararg(args)
                return self.host.tail_call(
                    self.http_failed,
                    self.env,
                    receiver,
                    source,
                    self.string("java.net.UnknownHostException"),
                    self.string("offline"),
                    self.string(""),
                    1,
                )
        if slot == 142 and (owner, name, sig) == (
            "com/xbox/httpclient/NetworkObserver",
            "Initialize",
            "(Landroid/content/Context;)V",
        ):
            self.host.logs.append(("Host", "NetworkObserver offline"))
            return 0
        if (
            slot == 115
            and name == "getInstance"
            and sig == f"()L{owner};"
            and owner
            in (
                "com/mojang/minecraftpe/CocosUIKeyboard",
                "com/mojang/minecraftpe/CocosWebView",
                "com/mojang/minecraftpe/CocosUIMTextFont",
                "com/mojang/minecraftpe/CCLive",
                "com/mojang/minecraftpe/Photo",
            )
        ):
            if owner not in self.singletons:
                ref = self.host.alloc(8)
                self.singletons[owner] = ref
                self.objects[ref] = owner
            return self.singletons[owner]
        if slot == 35:
            if receiver == self.activity and (owner, name, sig) == (
                "android/content/Context",
                "getPackageName",
                STRING,
            ):
                return self.string("com.netease.mctest")
            if (owner, name, sig) == ("java/lang/Class", "getClassLoader", "()Ljava/lang/ClassLoader;"):
                return self.loader
            if (owner, name, sig) == (
                "java/lang/ClassLoader",
                "findClass",
                "(Ljava/lang/String;)Ljava/lang/Class;",
            ):
                ref = self.host.first_vararg(args)
                return self.clazz(self.strings[ref].replace(".", "/"))
            if (owner, name, sig) == (
                "android/content/ContextWrapper",
                "getCacheDir",
                "()Ljava/io/File;",
            ):
                return self.cache
            if receiver == self.cache and (owner, name, sig) == ("java/io/File", "getPath", STRING):
                return self.string("/data/cache")
        if receiver == self.activity and owner == MAIN:
            if slot == 35:
                if (name, sig) == ("getImageData", "(Ljava/lang/String;)[I"):
                    path = self.strings[self.host.first_vararg(args)]
                    try:
                        self.host.fs.stat(path)
                    except OSError:
                        if path.startswith("/") or self.host.assets.lookup(asset_path(path)) is None:
                            return 0  # BitmapFactory and AssetManager both missed
                    raise RuntimeError(f"image decoding required: {path}")
                if (name, sig) == ("getRomSize", STRING):
                    try:
                        return self.string(str(self.host.fs.space("/data/files").capacity))
                    except OSError:
                        return self.string("")
                if sig == STRING and name in MAIN_STRINGS:
                    return self.string(MAIN_STRINGS[name])
                if (name, sig) == ("createUUID", STRING):
                    return self.string(str(uuid.uuid4()))
                if (name, sig) == (
                    "getLegacyExternalStoragePath",
                    "(Ljava/lang/String;)Ljava/lang/String;",
                ):
                    # The legacy public directory and the app-specific external
                    # directory are distinct. Reporting the latter as both causes
                    # the engine to wait for an impossible migration to itself.
                    child = self.strings[self.host.first_vararg(args)]
                    path = "/sdcard/" + child.lstrip("/")
                    try:
                        legacy = self.host.fs.stat(path).directory and self.host.fs.writable(path)
                    except OSError:
                        legacy = False
                    return self.string("/sdcard" if legacy else "")
                if (name, sig) == ("getHardwareInfo", f"()L{HARDWARE};"):
                    return self.hardware
                if (name, sig) == ("getBatteryMonitor", f"()L{BATTERY};"):
                    return self.battery
                if (name, sig) == ("getThermalMonitor", f"()L{THERMAL};"):
                    return self.thermal
            if (
                slot == 38
                and sig == "(Ljava/lang/String;Ljava/lang/String;)Z"
                and name in ("copyInnerAssetDir", "copyInnerAssetFile")
            ):
                argv = self.host.varargs(args)
                src, dest = self.strings[next(argv)], self.strings[next(argv)]
                try:
                    count = install(
                        self.host.fs, self.host.assets, src, dest, name == "copyInnerAssetDir"
                    )
                except OSError:
                    count = 0
                self.host.asset_copies.append((src, dest, count))
                return int(bool(count))
            if (
                slot == 53
                and name in ("calculateAvailableDiskFreeSpace", "getUsableSpace")
                and sig == "(Ljava/lang/String;)J"
            ):
                path = self.strings[self.host.first_vararg(args)]
                try:
                    available = self.host.fs.space(path).available
                except OSError:
                    available = 0
                self.host.space_queries.append((path, available))
                return available
            if slot == 62 and (name, sig) == (
                "initEnvSDK",
                "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
            ):
                # No external SDK or outbound traffic in this offline process.
                self.host.logs.append(("Host", "initEnvSDK unavailable (offline)"))
                return 0
            if slot == 62 and (name, sig) == ("setVolume", "(F)V"):
                # JNI ... promotes float to double; AArch64 has its own FP save area.
                self.volume = self.host.varargs(args).double()
                return 0
            if slot == 62 and (name, sig) == ("setKeepScreenOnFlag", "(Z)V"):
                self.keep_screen_on = bool(self.host.first_vararg(args) & 1)
                return 0
            if slot == 53 and sig == "()J":
                clock = self.host.scheduler
                if name == "getTimeFromProcessStart":
                    return (clock.now - clock.start) // 1000000
                if name == "getNtesAppInitStartTime":
                    return (clock.start + clock.epoch) // 1000000
            if slot == 62 and (name, sig) == ("setRuntimeMsg", "(Ljava/lang/String;)V"):
                ref = self.host.first_vararg(args)
                if ref:
                    self.runtime_message(self.strings[ref])
                return 0
            if slot == 62 and (name, sig) == ("tick", "()V"):
                self.ticks += 1
                return self.launch.tick(self) if self.launch else 0
            if slot == 62 and (name, sig) == ("runNativeCallbackOnUiThread", "(J)V"):
                self.host.scheduler.invoke_ui(
                    self.ui_entry, (self.env, self.activity, self.host.first_vararg(args))
                )
                return 0
            if (
                slot == 35
                and name in ("getBroadcastAddresses", "getIPAddresses")
                and sig == "()[Ljava/lang/String;"
            ):
                ref = self.host.alloc(8)
                self.arrays[ref] = []
                return ref
            if slot == 38 and (name, sig) == ("supportsTTSLanguage", "(Ljava/lang/String;)Z"):
                return 0
            if slot == 62 and (name, sig) == ("stopTextToSpeech", "()V"):
                return 0
            if slot == 38 and (name, sig) == ("supportsSizeQuery", "(Ljava/lang/String;)Z"):
                path = self.strings[self.host.first_vararg(args)]
                try:
                    self.host.fs.space(path)
                except OSError:
                    return 0
                return 1
            if slot == 62 and (name, sig) == ("setTTSLanguage", "(Ljava/lang/String;)V"):
                self.tts_language = self.strings[self.host.first_vararg(args)]
                return 0
            if slot == 62 and (name, sig) == (
                "updateLocalization",
                "(Ljava/lang/String;Ljava/lang/String;)V",
            ):
                argv = self.host.varargs(args)
                self.language = self.strings[next(argv)]
                self.country = self.strings[next(argv)]
                return 0
            if slot == 62 and (name, sig) == ("hideLogo", "(Z)V"):
                self.logo_hidden = True
                return 0
            if slot == 62 and (name, sig) == ("deviceIdCorrelationStart", "()V"):
                self.host.logs.append(("Host", "device correlation unavailable (offline)"))
                return 0
            if slot == 62 and (name, sig) == (
                "postPyErrorDump",
                "(Ljava/lang/String;Ljava/lang/String;)V",
            ):
                if self.launch:
                    message = self.strings.get(self.host.first_vararg(args), "")
                    self.launch.python_error(self.ticks, message)
                # Offline diagnostic only: do not forward guest exception data.
                self.host.logs.append(("Host", "guest reported postPyErrorDump"))
                return 0
            if slot == 62 and (name, sig) == ("extendFunc", "(Ljava/lang/String;)V"):
                request = json.loads(self.strings[self.host.first_vararg(args)])
                if isinstance(request, dict) and request.get("methodId") == "extMpayConfig":
                    self.host.logs.append(("Host", "payment SDK unavailable (offline)"))
                    return 0
            if slot == 38 and (name, sig) == ("unisdkInit", "()Z"):
                # Same offline lifecycle as NetherLink's NlGameActivity.
                self.host.logs.append(("Host", "unisdk_init_skipped"))
                return 1
            if slot == 62 and (name, sig) == ("initCCVoice", "()V"):
                self.host.logs.append(("Host", "voice service unavailable (offline)"))
                return 0
            if slot == 62 and (name, sig) == (
                "setDumpUserInfo",
                "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
            ):
                return 0  # No crash reporter; do not retain guest user information.
            if slot == 62 and (name, sig) == ("launchGameCallback", "(I)V"):
                self.host.logs.append(("MCPE", "launchGameCallback"))
                return 0
            if slot == 38 and (name, sig) == ("getIsEmulator", "()Z"):
                return 1  # The guest CPU and Android environment are emulated.
            if slot == 35 and (name, sig) == ("getPropStr", "(Ljava/lang/String;)Ljava/lang/String;"):
                return self.string("")  # MainActivity maps absent SDK properties to empty strings.
            if slot == 62 and (name, sig) == ("postAsync", "(Ljava/lang/String;Ljava/lang/String;)V"):
                self.host.logs.append(("Host", "HTTP POST unavailable (offline)"))
                return 0
            if slot == 62 and (name, sig) == ("releaseMulticast", "()V"):
                return 0  # No Wi-Fi multicast lock in the offline host.
            if slot == 35 and (name, sig) in (
                ("reviewNickname", "([B)Ljava/lang/String;"),
                ("reviewWords", "(Ljava/lang/String;Ljava/lang/String;[B)Ljava/lang/String;"),
            ):
                # EnvManager's unavailable/error response; never claim SDK approval.
                return self.string(json.dumps({"code": 100, "message": "offline", "regularId": "-1"}))
            if slot == 62 and (name, sig) == ("checkFullScreen", "()V"):
                return 0  # No Android system bars on the offscreen surface.
            if slot == 62 and (name, sig) == ("changeOrientation", "(I)V"):
                # MainActivity maps 2 to SENSOR_LANDSCAPE. Our window is fixed landscape.
                if self.host.first_vararg(args) & 0xFFFFFFFF == 2:
                    return 0
                raise RuntimeError("unsupported orientation for fixed landscape surface")
            if slot == 62 and sig == "()V" and name in ("lockCursor", "unlockCursor"):
                # Offscreen guest capture state only; never lock the Windows desktop cursor.
                self.cursor_locked = name == "lockCursor"
                return 0
            if slot == 50 and sig == "()I" and name in MAIN_INTS:
                return MAIN_INTS[name]
            if slot == 53 and sig == "()J":
                memory = {
                    "getTotalMemory": 4096,
                    "getMemoryLimit": 3840,
                    "getLowMemoryThreshold": 256,
                    "getUsedMemory": 1024,
                    "getFreeMemory": 3072,
                }
                if name in memory:
                    return memory[name] << 20
            if (
                slot == 38
                and sig == "()Z"
                and name
                in (
                    "checkKeepStartSize",
                    "isTablet",
                    "isDeviceRooted",  # guest has no root services
                    "getIsRoot",
                    "hasWriteExternalStoragePermission",
                    "isChromebook",
                    "hasNotchInScreen",
                    "isTTSInstalled",
                    "isTTSEnabled",
                    "getIsRunningInBrowserStack",
                    "hasAudioPermission",
                    "hasReadMediaImagesPermission",
                )
            ):
                return 0
            if slot == 62 and (name, sig) == ("setCachedDeviceId", "(Ljava/lang/String;)V"):
                self.cached_id = self.strings[self.host.first_vararg(args)]
                return 0
        if owner == BATTERY and receiver == self.battery and slot == 50 and sig == "()I":
            battery = {
                "getBatteryLevel": 100,
                "getBatteryScale": 100,
                "getBatteryStatus": 5,
                "getBatteryTemperature": 250,
            }
            if name in battery:
                return battery[name]
        if (
            owner == THERMAL
            and receiver == self.thermal
            and slot == 38
            and (name, sig) == ("getLowPowerModeEnabled", "()Z")
        ):
            return 0
        if owner == HARDWARE:
            if receiver == self.hardware:
                if slot == 35 and sig == STRING and name == "getSecureId":
                    return self.string(self.secure_id)
                if slot == 35 and sig == STRING and name == "getInstallerPackageName":
                    return self.string("")
                if slot == 50 and (name, sig) == ("getSignaturesHashCode", "()I"):
                    return package_hash(self.host.apk)
                if slot == 38 and (name, sig) == ("getIsRooted", "()Z"):
                    return 0
            if slot == 115 and sig == STRING and name in CPU_STRINGS:
                return self.string(CPU_STRINGS[name])
            if slot == 130 and sig == "()I" and name in CPU_INTS:
                return CPU_INTS[name]
            if slot == 35 and receiver == self.hardware and (name, sig) == ("getAndroidVersion", STRING):
                return self.string("15")
        raise MissingAdapter(f"unimplemented Java call {owner}.{name}{sig} (JNI slot {slot})")

    def dispatch(self, name, a, b, c, d):
        h = self.host
        write = h.uc.mem_write
        if a == self.vm and name in ("vm:4", "vm:6"):  # AttachCurrentThread / GetEnv
            write(b, struct.pack("<Q", self.env))
            return 0
        if a != self.env or not name.startswith("jni:"):
            raise RuntimeError(f"bad JNI receiver for {name}")
        slot = int(name[4:])
        if slot == 6:  # FindClass
            return self.clazz(h.text(b))
        if slot in (20, 21, 25):  # PopLocalFrame / NewGlobalRef / NewLocalRef
            return b
        if slot in (15, 17, 19, 22, 23, 228):
            return 0  # no pending exceptions or GC in the probe
        if slot == 29:  # NewObjectV
            owner = self.class_name(b)
            method = next((k for k, v in self.methods.items() if v == c), None)
            if (
                method == ("jni:33", "java/security/spec/X509EncodedKeySpec", "<init>", "([B)V")
                and owner == method[1]
            ):
                ref = h.alloc(8)
                self.objects[ref] = owner
                self.key_specs[ref] = bytes(self.arrays[h.first_vararg(d)])
                return ref
            if owner == HTTP_REQUEST and method == (
                "jni:33",
                owner,
                "<init>",
                "(Landroid/content/Context;)V",
            ):
                ref = h.alloc(8)
                self.objects[ref] = owner
                return ref
            raise MissingAdapter(f"unsupported Java constructor: {method}")
        if slot == 31:
            return self.clazz("java/lang/Class" if b in self.classes.values() else self.objects[b])
        if slot in (33, 113):  # Get[Static]MethodID
            key = (name, self.class_name(b), h.text(c), h.text(d))
            if key not in self.methods:
                self.methods[key] = h.alloc(8)
            return self.methods[key]
        if slot in (35, 38, 50, 53, 62, 115, 130, 142):  # Call[Static]<type>MethodV
            return self.invoke(slot, b, c, d)
        if slot in (94, 144):  # Get[Static]FieldID
            ref = h.alloc(8)
            self.fields[ref] = (h.text(c), h.text(d))
            return ref
        if slot == 100 and b == self.config and self.fields[c][1] == "I":
            return {
                "densityDpi": 160,
                "screenWidthDp": 1280,
                "screenHeightDp": 720,
                "orientation": 2,
            }.get(self.fields[c][0], 0)
        if slot == 102 and b == self.config and self.fields[c] == ("fontScale", "F"):
            h.uc.reg_write(UC_ARM64_REG_S0, 0x3F800000)
            return 0
        if (
            slot == 150
            and self.class_name(b) == "android/os/Build$VERSION"
            and self.fields[c] == ("SDK_INT", "I")
        ):
            return 35
        if (
            slot == 150
            and self.class_name(b) == "android/util/Base64"
            and self.fields[c] == ("DEFAULT", "I")
        ):
            return 0
        if slot == 184 and isinstance(self.arrays.get(b), bytearray):
            if c:
                write(c, b"\1")
            return h.blob(bytes(self.arrays[b]))
        if slot == 192 and isinstance(self.arrays.get(b), bytearray):
            if d in (0, 1):
                self.arrays[b][:] = h.read(c, len(self.arrays[b]))
            return 0
        if slot == 164:  # GetStringLength counts UTF-16 code units.
            return len(self.strings[b].encode("utf-16-le", "surrogatepass")) // 2
        if slot == 165:
            if c:
                write(c, b"\1")
            return h.blob(self.strings[b].encode("utf-16-le", "surrogatepass") + b"\0\0")
        if slot == 166:
            return 0
        if slot == 167:  # NewStringUTF: optional HTTP content type may be null.
            return self.string(h.text(b)) if b else 0
        if slot == 169:
            if c:
                write(c, b"\1")
            return h.blob(self.strings[b].encode() + b"\0")
        if slot == 170:
            return 0
        if slot == 176 and b <= 16 << 20:  # NewByteArray
            ref = h.alloc(8)
            self.arrays[ref] = bytearray(b)
            return ref
        if slot in (200, 208) and isinstance(self.arrays.get(b), bytearray):
            data = self.arrays[b]
            if c + d > len(data):
                raise RuntimeError("JNI byte array range error")
            ptr = h.uc.reg_read(UC_ARM64_REG_X0 + 4)
            if slot == 200:
                write(ptr, bytes(data[c : c + d]))
            else:
                data[c : c + d] = h.read(ptr, d)
            return 0
        if slot == 171 and b in self.arrays:
            return len(self.arrays[b])
        if slot == 173 and b in self.arrays:
            return self.arrays[b][c]
        if slot == 215:  # RegisterNatives
            owner = self.class_name(b)
            for key, sig, fn in struct.iter_unpack("<QQQ", h.read(c, 24 * d)):
                self.natives[(owner, h.text(key), h.text(sig))] = fn
            return 0
        if slot == 219:
            write(b, struct.pack("<Q", self.vm))
            return 0
        raise MissingAdapter(f"unimplemented JNI slot {slot}")
