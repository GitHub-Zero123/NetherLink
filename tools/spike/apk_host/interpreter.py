"""Read-only diagnostics for the dev APK's 64-bit CPython 2.7 release ABI.

Only consult the guest allocation arena, never dereference guest pointers on
the host. An unknown layout yields no evidence, not a successful RPC.
"""

import re
import struct

from .heap import BASE

CHUNK = 4 << 20
MODULES = ("init", "json", "clientlevel", "singletonMgr", "webview", "world")


def inspect_interpreter(host):
    end = host.heap.top

    def contains(address, size):
        return BASE <= address and address + size <= end

    def word(address):
        return struct.unpack("<Q", host.read(address, 8))[0]

    def matches(pattern):
        # Include the boundary so a string or dict entry can span two reads.
        for addr in range(BASE, end, CHUNK):
            data = host.read(addr, min(end - addr, CHUNK + len(pattern) - 1))
            i = data.find(pattern)
            while i >= 0:
                yield addr + i
                i = data.find(pattern, i + 1)

    # PyStringObject: refcnt, type, size, hash, state, inline NUL-terminated data.
    def string(ptr, string_type):
        if not contains(ptr, 37) or word(ptr + 8) != string_type:
            return b""
        size = word(ptr + 16)
        if size > 512 or not contains(ptr + 36, size + 1):
            return b""
        return host.read(ptr + 36, size)

    def dictionary(ptr, string_type):
        if not contains(ptr, 48):
            return {}
        fill, used, mask, table = struct.unpack("<4Q", host.read(ptr + 16, 32))
        count = mask + 1
        if not 0 < used <= fill < count <= 8192 or count & mask or not contains(table, count * 24):
            return {}
        return {
            string(key, string_type): value
            for _, key, value in struct.iter_unpack("<3Q", host.read(table, count * 24))
            if key and value
        }

    # Look for a PyDictEntry keyed by "sys", then prove the object graph
    # closes: sys.md_dict["modules"]["sys"] must be the very same module.
    candidates = 0
    for addr in matches(b"sys\0"):
        key = addr - 36
        if key % 8 or not contains(key, 40) or not word(key + 8) or word(key + 16) != 3:
            continue
        digest = word(key + 24)
        if digest == 0xFFFFFFFFFFFFFFFF:
            continue  # unhashed strings cannot be dictionary keys
        candidates += 1
        if candidates > 8:
            break
        string_type = word(key + 8)
        for entry in matches(struct.pack("<QQ", digest, key)):
            if entry % 8 or not contains(entry, 24):
                continue
            module = word(entry + 16)
            if not contains(module, 24):
                continue
            fields = dictionary(word(module + 16), string_type)
            if string(fields.get(b"platform", 0), string_type) != b"android":
                continue
            version = string(fields.get(b"version", 0), string_type).partition(b" ")[0]
            if not re.fullmatch(rb"2\.7\.[0-9]{1,3}", version):
                continue
            modules = dictionary(fields.get(b"modules", 0), string_type)
            if modules.get(b"sys") != module:
                continue
            module_type = word(module + 8)
            if not module_type:
                continue
            loaded = []
            for name in MODULES:
                value = modules.get(name.encode(), 0)
                if contains(value, 24) and word(value + 8) == module_type:
                    loaded.append(name)
            return {"version": version.decode("ascii"), "platform": "android", "loaded": loaded}
    return None
