"""In-process test checkpoint. No pickle files, native handles or APK data on disk."""

import copy
import ctypes as ct

from unicorn import UC_PROT_WRITE

from . import angle
from .assets import ApkAssets
from .mappings import LOW
from .memory_volume import MemoryVolume
from .runtime import TRAPS


class _GuestIO:
    """Record only the host boundary used by Angle.dispatch.

    Replay must produce exactly the same GL object names, query results and
    guest writes. Never replay allocations/writes against live guest memory.
    """

    def __init__(self, host, events):
        self.host = host
        self.events = events

    @property
    def uc(self):
        return self

    @property
    def heap(self):
        return self

    def _call(self, target, method, args):
        if self.host is None:
            try:
                event, inputs, result = next(self.events)
            except StopIteration as exc:
                raise RuntimeError(f"unexpected ANGLE replay input: {method}") from exc
            if (event, inputs) != (method, args):
                raise RuntimeError(f"ANGLE replay diverged at {method}")
            return result
        result = getattr(target, method)(*args)
        self.events.append((method, args, result))
        return result

    def __getattr__(self, method):
        if method in ("reg_read", "mem_write"):
            target = self.host.uc if self.host else None
        elif method == "remaining":
            target = self.host.heap if self.host else None
        elif method in ("read", "alloc", "blob", "trap", "cstr", "text"):
            target = self.host
        else:
            raise AttributeError(method)
        return lambda *args: self._call(target, method, args)


class RecordedAngle:
    """Rebuild the offscreen context from the actual initialization/draw trace."""

    def __init__(self, folder):
        self.folder = folder
        self.renderer = angle.Angle(folder)
        self.trace = []
        self.recording = True
        self.trace_bytes = 0

    @property
    def info(self):
        return self.renderer.info

    @property
    def frame(self):
        return self.renderer.frame

    def dispatch(self, host, *args):
        if not self.recording:
            return self.renderer.dispatch(host, *args)
        events = []
        guest = _GuestIO(host, events)
        guest.window = host.window
        result = self.renderer.dispatch(guest, *args)
        self.trace_bytes += sum(
            len(arg) for _, inputs, value in events for arg in (*inputs, value) if isinstance(arg, bytes)
        )
        if self.trace_bytes > 512 << 20 or len(self.trace) >= 500_000:
            raise RuntimeError("checkpoint graphics trace too large; use an earlier tick")
        self.trace.append((args, events, result))
        return result

    def restore(self, window):
        self.renderer.close()
        self.renderer = angle.Angle(self.folder)
        self.renderer.capture = False
        for args, events, expected in self.trace:
            guest = _GuestIO(None, iter(events))
            guest.window = window
            result = self.renderer.dispatch(guest, *args)
            if result != expected or next(guest.events, None) is not None:
                raise RuntimeError(f"ANGLE replay diverged at {args[0]}")
        self.renderer.capture = True
        self.renderer.info = self.saved_info.copy()
        self.renderer.frame = self.saved_frame

    def close(self):
        self.renderer.close()


def _clone(host, state):
    # Preserve identity of native hooks, CPU and open archive. CPU contexts
    # saved by the scheduler are immutable: each switch saves a fresh object.
    scheduler = state["scheduler"]
    shared = [
        host,
        host.uc,
        host.native_libc,
        state.get("apk"),
        state.get("angle"),
        scheduler.progress,
        scheduler.block_budget,
        *state["jumps"].values(),
    ]
    shared.extend(t.context for t in scheduler.threads.values())
    memo = {id(obj): obj for obj in shared}
    # ZipExtFile is not copyable. MemoryVolume readers seek to the descriptor
    # offset on every read and can be reopened lazily from the immutable APK.
    for fd in state["file_api"].fds.values():
        reader = fd.file.reader
        if reader is not None:
            memo[id(reader)] = None
    for verifier in state["jni"].verifiers.values():
        if verifier.key is not None:
            memo[id(verifier.key)] = verifier.key
        if verifier.digest is not None:
            memo[id(verifier.digest)] = verifier.digest.copy()
    # Millions of scalar allocations. Avoid walking every int in deepcopy.
    heap = state["heap"]
    clone = copy.copy(heap)
    clone.starts = heap.starts[:]
    clone.sizes = heap.sizes.copy()
    clone.free_lists = heap.free_lists.copy()
    for size, entries in clone.free_lists.items():
        clone.free_lists[size] = entries.copy()
    memo[id(heap)] = clone
    return copy.deepcopy(state, memo)


def _regions(cpu):
    return {(lo, hi - lo + 1, mode) for lo, hi, mode in cpu.mem_regions()}


class Checkpoint:
    """One repeatable checkpoint at a parked UI boundary, for a single Host."""

    def __init__(self, host):
        if host.thread != 1 or host.scheduler.current.wait != ("host", 0) or host.sorts:
            raise RuntimeError("checkpoint requires an idle host boundary")
        if host.asset_provider is not None and type(host.asset_provider) is not ApkAssets:
            raise ValueError("checkpoint requires APK assets")
        if any(type(m.volume) is not MemoryVolume for m in host.fs.mounts.values()):
            raise ValueError("checkpoint requires isolated memory volumes")
        angle = getattr(host, "angle", None)
        if angle is not None:
            if not isinstance(angle, RecordedAngle) or not angle.recording:
                raise ValueError("checkpoint requires recording from the first EGL call")
            angle.recording = False
            angle.saved_info = angle.info.copy()
            angle.saved_frame = angle.frame
        self.host = host
        self.state = _clone(host, vars(host))
        self.cpu = host.uc.context_save()
        self.regions = _regions(host.uc)
        self.slots = bytes(host.native_libc.slots) if host.native_libc else None
        self.blocks = []
        chunk = 8 << 20
        for base, size, prot in sorted(self.regions):
            # ELF text/rodata are immutable. Import stubs are RX but extended
            # by the host. Anonymous mappings can change permissions.
            if prot & UC_PROT_WRITE or base == TRAPS or base >= LOW:
                for offset in range(0, size, chunk):
                    address = base + offset
                    self.blocks.append((address, host.read(address, min(chunk, size - offset))))

    def restore(self):
        host = self.host
        cpu = host.uc
        host.file_api.close_all()
        current = _regions(cpu)
        for base, size, _ in current - self.regions:
            cpu.mem_unmap(base, size)
        for base, size, prot in self.regions - current:
            cpu.mem_map(base, size, prot)
        for address, data in self.blocks:
            cpu.mem_write(address, data)
        cpu.context_restore(self.cpu)
        state = _clone(host, self.state)
        vars(host).clear()
        vars(host).update(state)
        if self.slots is not None:
            ct.memmove(host.native_libc.slots, self.slots, len(self.slots))
            host.native_libc.error = None
        if getattr(host, "angle", None):
            host.angle.restore(host.window)
