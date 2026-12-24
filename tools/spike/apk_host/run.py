"""Run targeted Android native entry points directly from a trusted APK."""

import argparse
import json
import sys
from zipfile import BadZipFile

from loader import load
from runtime import Host
from unicorn import UcError
from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC

# Omit optional profiler startup and its consumers together, in guest relocations only.
TRACY = {
    "_ZN5tracy15StartupProfilerEv",
    "_ZN5tracy16ShutdownProfilerEv",
    "_ZN5tracy13SetThreadNameEPKc",
    "_ZN5tracy21SetThreadNameWithHintEPKci",
}

PROFILES = {
    "engine": (
        "libminecraftpe.so",
        "com/mojang/minecraftpe/MainActivity",
        ["nativeGetGameSemVerString", "nativeGetEngineVersion"],
    ),
    "agent": (
        "libnetherlink_agent.so",
        "dev/netherlink/agent/NativeAgent",
        ["version", "abi", "status"],
    ),
}


def run(apk, profile, activity=False, probe=False):
    if (activity or probe) and profile != "engine":
        raise ValueError("activity and probe require engine profile")
    host = Host(TRACY if probe else ())
    jni = host.jni
    name, owner, methods = PROFILES[profile]
    libraries = load(host, apk, name)
    lib = libraries[-1]
    result = {
        "libraries": [s.name for s in libraries],
        "relocations": sum(s.relocations for s in libraries),
    }
    result["constructors"] = sum(len(s.constructors) for s in libraries)
    version = host.call("JNI_OnLoad", lib.exports["JNI_OnLoad"], jni.vm, 0)
    if version not in (0x10004, 0x10006):
        raise RuntimeError(f"JNI_OnLoad returned {version:#x}")
    result["JNI_OnLoad"] = hex(version)
    for method in methods:
        symbol = f"Java_{owner.replace('/', '_')}_{method}"
        receiver = jni.activity if profile == "engine" else jni.clazz(owner)
        handle = host.call(method, lib.exports[symbol], jni.env, receiver)
        result[method] = jni.strings[handle]
    if activity or probe:
        entry = lib.exports["Java_com_google_androidgamesdk_GameActivity_initializeNativeCode"]
        paths = [jni.string(s) for s in ("/data/files", "/sdcard/files", "/sdcard/obb")]
        result["activity"] = host.call(
            "initializeNativeCode", entry, jni.env, jni.activity, *paths, jni.assets, 0, jni.config
        )
        result["registered"] = [list(key) for key in jni.natives]
        if not result["activity"] or not host.worker_context:
            raise RuntimeError("activity did not complete its worker handshake")
        result["worker"] = hex(host.worker[0])
    if probe:
        try:
            host.resume_worker()
        except (RuntimeError, UcError, KeyError) as exc:
            result["blocked"] = str(exc)
            result["pc"] = hex(host.uc.reg_read(UC_ARM64_REG_PC))
            result["lr"] = hex(host.uc.reg_read(UC_ARM64_REG_LR))
        result["overrides"] = sorted(name for name in host.overrides if host.calls[name])
        result["assets"] = host.asset_reads
    result.update(
        method_lookups=len(jni.methods),
        distinct_calls=len(set(jni.invoked)),
        invoked=jni.invoked,
        classes=list(jni.classes),
        methods=list(jni.methods),
        logs=host.logs,
        calls=host.calls,
    )
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", choices=PROFILES)
    parser.add_argument("apk")
    parser.add_argument(
        "--activity", action="store_true", help="initialize GameActivity and wait for worker ready"
    )
    parser.add_argument(
        "--probe", action="store_true", help="continue worker until first unsupported operation"
    )
    args = parser.parse_args()
    try:
        report = run(args.apk, args.profile, args.activity, args.probe)
        print(json.dumps(report, indent=2))
        if "blocked" in report:
            sys.exit(2)
    except (RuntimeError, KeyError, ValueError, OSError, BadZipFile, UcError) as error:
        sys.exit(str(error))
