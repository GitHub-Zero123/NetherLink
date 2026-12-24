"""JNI invocation / native interface slots used by the two target APKs."""

import secrets
import struct
import uuid

from package_info import package_hash
from unicorn.arm64_const import UC_ARM64_REG_S0

MAIN = "com/mojang/minecraftpe/MainActivity"
HARDWARE = "com/mojang/minecraftpe/HardwareInformation"
BATTERY = "com/mojang/minecraftpe/BatteryMonitor"
THERMAL = "com/mojang/minecraftpe/ThermalMonitor"
STRING = "()Ljava/lang/String;"
MODEL = "NetherLink Win64"

# Class and method lookup is symbolic. Invocation is strict: no universal null/zero stub.
MAIN_STRINGS = {
    "getInternalStoragePath": "/data/files",
    "getExternalStoragePath": "/sdcard/files",
    "getFilesStoragePath": "/data/files",
    "getFileSharingStoragePath": "/data/files",
    "getGalleryPath": "/sdcard/Pictures",
    "getDeviceModel": MODEL,
    "getSysLanguage": "zh_CN",
    "getOSVersion": "15",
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
    "getLogoStep": 3,  # No Java splash view; final state set by MainActivity$10.
    "getAndroidVersion": 35,
    "getDisplayWidth": 1280,
    "getDisplayHeight": 720,
    "getScreenWidth": 1280,
    "getScreenHeight": 720,
    "getPlatformDpi": 160,
    "getDensityDpi": 160,
}
CPU_INTS = {"getCPUBits": 64, "getNumCores": 1, "getPerformanceCoreCount": 1, "getNumClusters": 1}


class Jni:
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
        self.ui_entry = None
        self.classes = {}
        self.methods = {}
        self.invoked = []
        self.ticks = 0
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

    def invoke(self, slot, receiver, method_id, args):
        method = next((k for k, v in self.methods.items() if v == method_id), None)
        if not method:
            raise RuntimeError(f"unknown jmethodID {method_id:#x}")
        lookup, owner, name, sig = method
        static = lookup == "jni:113"
        if static != (slot in (115, 130, 142)) or (static and receiver != self.clazz(owner)):
            raise RuntimeError(f"invalid static dispatch for {method}")
        self.invoked.append(method)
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
            )
        ):
            if owner not in self.singletons:
                ref = self.host.alloc(8)
                self.singletons[owner] = ref
                self.objects[ref] = owner
            return self.singletons[owner]
        if slot == 35:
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
                if sig == STRING and name in MAIN_STRINGS:
                    return self.string(MAIN_STRINGS[name])
                if (name, sig) == ("createUUID", STRING):
                    return self.string(str(uuid.uuid4()))
                if (name, sig) == (
                    "getLegacyExternalStoragePath",
                    "(Ljava/lang/String;)Ljava/lang/String;",
                ):
                    return self.string("/sdcard/files")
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
                return int(self.host.mounts.copy(self.host.apk, src, dest, name == "copyInnerAssetDir"))
            if slot == 62 and (name, sig) == (
                "initEnvSDK",
                "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
            ):
                # No external SDK or outbound traffic in this offline process.
                self.host.logs.append(("Host", "initEnvSDK unavailable (offline)"))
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
            if slot == 62 and (name, sig) == ("tick", "()V"):
                self.ticks += 1
                return 0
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
        raise RuntimeError(f"unimplemented Java call {owner}.{name}{sig} (JNI slot {slot})")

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
        if slot == 167:  # NewStringUTF: bootstrap uses ASCII / UTF-8 subset
            return self.string(h.text(b))
        if slot == 169:
            if c:
                write(c, b"\1")
            return h.blob(self.strings[b].encode() + b"\0")
        if slot == 170:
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
        raise RuntimeError(f"unimplemented JNI slot {slot}")
