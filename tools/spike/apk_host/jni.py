"""JNI invocation / native interface slots used by the two target APKs."""

import struct
import uuid

from unicorn.arm64_const import UC_ARM64_REG_S0

MAIN = "com/mojang/minecraftpe/MainActivity"
HARDWARE = "com/mojang/minecraftpe/HardwareInformation"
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
    "getLegacyDeviceID": "",
}
CPU_STRINGS = {
    "getDeviceModelName": MODEL,
    "getRawModelName": MODEL,
    "getCPUType": "arm64-v8a",
    "getCPUName": "AArch64",
    "getCPUFeatures": "fp asimd",
}
MAIN_INTS = {
    "getAndroidVersion": 35,
    "getDisplayWidth": 1280,
    "getDisplayHeight": 720,
    "getScreenWidth": 1280,
    "getScreenHeight": 720,
    "getPlatformDpi": 160,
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
        self.cache = host.alloc(8)
        self.objects = {
            self.activity: MAIN,
            self.assets: "android/content/res/AssetManager",
            self.config: "android/content/res/Configuration",
            self.hardware: HARDWARE,
            self.cache: "java/io/File",
            self.loader: "java/lang/ClassLoader",
        }
        self.classes = {}
        self.methods = {}
        self.invoked = []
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
        if static != (slot in (115, 130)) or (static and receiver != self.clazz(owner)):
            raise RuntimeError(f"invalid static dispatch for {method}")
        self.invoked.append(method)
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
            if slot == 50 and sig == "()I" and name in MAIN_INTS:
                return MAIN_INTS[name]
            if slot == 53 and (name, sig) == ("getTotalMemory", "()J"):
                return 4 << 30
            if (
                slot == 38
                and sig == "()Z"
                and name in ("checkKeepStartSize", "isTablet", "hasWriteExternalStoragePermission")
            ):
                return 0
            if slot == 62 and (name, sig) == ("setCachedDeviceId", "(Ljava/lang/String;)V"):
                self.cached_id = self.strings[self.host.first_vararg(args)]
                return 0
        if owner == HARDWARE:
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
        if slot in (35, 38, 50, 53, 62, 115, 130):  # Call[Static]<type>MethodV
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
        if slot == 167:  # NewStringUTF: bootstrap uses ASCII / UTF-8 subset
            return self.string(h.text(b))
        if slot == 169:
            if c:
                write(c, b"\1")
            return h.blob(self.strings[b].encode() + b"\0")
        if slot == 170:
            return 0
        if slot == 215:  # RegisterNatives
            owner = self.class_name(b)
            for key, sig, fn in struct.iter_unpack("<QQQ", h.read(c, 24 * d)):
                self.natives[(owner, h.text(key), h.text(sig))] = fn
            return 0
        if slot == 219:
            write(b, struct.pack("<Q", self.vm))
            return 0
        raise RuntimeError(f"unimplemented JNI slot {slot}")
