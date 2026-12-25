"""Bounded, single-CPU guest pthread scheduling for GameActivity startup."""

import struct
import time
from dataclasses import dataclass, field

from .arm64 import (
    UC_ARM64_REG_LR,
    UC_ARM64_REG_PC,
    UC_ARM64_REG_SP,
    UC_ARM64_REG_TPIDR_EL0,
    UC_ARM64_REG_X0,
    UC_PROT_READ,
    UC_PROT_WRITE,
)
from .loader import PAGE


@dataclass
class Thread:
    tid: int
    entry: int
    arg: int
    tls: int
    errno: int
    stack: int
    context: object = None
    wait: tuple | None = None
    once_returns: list = field(default_factory=list)
    resume_lock: int = 0
    slices: int = 0
    deadline: int | None = None
    timed_out: bool = False
    io_result: int = 0
    detached: bool = False
    name: str = ""


class Scheduler:
    def __init__(self, host, stack_top, stop_pc):
        self.host = host
        self.cpu = host.uc
        self.stop_pc = stop_pc
        self.current = Thread(1, 0, 0, host.alloc(PAGE), host.alloc(4), stack_top)
        self.threads = {1: self.current}
        self.cpu.reg_write(UC_ARM64_REG_TPIDR_EL0, self.current.tls)
        self.locks = {}
        self.semaphores = {}
        self.ui_task = None
        self.ui_caller = None
        self.preferred = None
        self.now = self.start = time.monotonic_ns()
        self.epoch = time.time_ns() - self.now
        self.pause = False
        self.cursor = None
        self.progress = None
        self.block_budget = None

    def spawn(self, entry, arg):
        tid = len(self.threads) + 1
        if tid > 32:
            raise RuntimeError("guest thread limit")
        base = 0x20000000 + tid * 0x800000
        size = 4 << 20
        self.cpu.mem_map(base, size, UC_PROT_READ | UC_PROT_WRITE)
        self.threads[tid] = Thread(
            tid, entry, arg, self.host.alloc(PAGE), self.host.alloc(4), base + size
        )
        return tid

    def block(self, kind, key):
        self.current.wait = (kind, key)
        if kind == "sleep":
            self.current.deadline = key
        self.cpu.emu_stop()

    def wake(self, kind, key, all_waiters=False):
        for thread in self.threads.values():
            if thread.wait == (kind, key):
                thread.wait = None
                thread.deadline = None
                if thread.tid == 1:
                    self.preferred = thread
                    self.cpu.emu_stop()
                if not all_waiters:
                    break

    def semaphore(self, op, addr, arg, value):
        counts = self.semaphores
        if op == "sem_init":
            if arg or value > 0x7FFFFFFF:
                return self.host.io.error(22)
            counts[addr] = value
            return 0
        if addr not in counts:
            return self.host.io.error(22)
        waiting = any(t.wait == ("sem", addr) for t in self.threads.values())
        if op == "sem_destroy":
            if waiting:
                return self.host.io.error(16)
            del counts[addr]
        elif op == "sem_post":
            if waiting:
                self.wake("sem", addr)
            elif counts[addr] == 0x7FFFFFFF:
                return self.host.io.error(75)
            else:
                counts[addr] += 1
        elif op in ("sem_trywait", "sem_wait", "sem_timedwait"):
            if counts[addr]:
                counts[addr] -= 1
            elif op == "sem_trywait":
                return self.host.io.error(11)
            else:
                if op == "sem_timedwait":
                    sec, ns = struct.unpack("<qq", self.host.read(arg, 16))
                    if not 0 <= ns < 10**9:
                        return self.host.io.error(22)
                    self.current.deadline = sec * 10**9 + ns - self.epoch
                self.block("sem", addr)
        else:
            raise RuntimeError(f"unsupported {op}")
        return 0

    def lock(self, addr, try_only=False):
        owner, depth = self.locks.get(addr, (self.current.tid, 0))
        if owner == self.current.tid:
            self.locks[addr] = owner, depth + 1
        elif try_only:
            return 16  # EBUSY
        else:
            self.current.resume_lock = addr
            self.block("mutex", addr)
        return 0

    def unlock(self, addr):
        owner, depth = self.locks[addr]
        if owner != self.current.tid:
            raise RuntimeError("guest mutex not owned")
        if depth == 1:
            del self.locks[addr]
            self.wake("mutex", addr)
        else:
            self.locks[addr] = owner, depth - 1
        return 0

    def wait_condition(self, cond, mutex):
        self.unlock(mutex)
        self.current.resume_lock = mutex
        self.block("cond", cond)
        return 0

    def activate(self, thread):
        self.current = thread
        if thread.context is None:
            self.cpu.reg_write(UC_ARM64_REG_X0, thread.arg)
            self.cpu.reg_write(UC_ARM64_REG_SP, thread.stack - 256)
            self.cpu.reg_write(UC_ARM64_REG_LR, self.stop_pc)
            self.cpu.reg_write(UC_ARM64_REG_PC, thread.entry)
        else:
            self.cpu.context_restore(thread.context)
        self.cpu.reg_write(UC_ARM64_REG_TPIDR_EL0, thread.tls)
        if thread.io_result:
            self.cpu.reg_write(UC_ARM64_REG_X0, thread.io_result)
            thread.io_result = 0
        if thread.timed_out:
            self.cpu.reg_write(UC_ARM64_REG_X0, 110)
            thread.timed_out = False

    def choose(self, after=None):
        if self.preferred:
            selected, self.preferred = self.preferred, None
            return selected
        tid = self.current.tid if after is None else after
        for thread in self.threads.values():
            if thread.deadline is not None and thread.deadline <= self.now:
                thread.timed_out = thread.wait[0] == "cond"
                if thread.wait[0] == "sem":
                    self.cpu.mem_write(thread.errno, struct.pack("<i", 110))
                    thread.io_result = (1 << 64) - 1
                thread.deadline = None
                thread.wait = None
        tasks = list(self.threads.values())
        for thread in tasks[tid:] + tasks[:tid]:
            if thread.wait is None:
                return thread
        deadlines = [t.deadline for t in tasks if t.deadline is not None]
        if deadlines:
            self.now = min(deadlines)
            return self.choose(after)
        raise RuntimeError(f"no runnable guest threads: {self.states()}")

    def invoke_ui(self, entry, args):
        # MainActivity uses FutureTask.get(): the submitting worker must not
        # continue until the native callback returns on the UI thread.
        if not entry or self.threads[1].wait != ("host", 0) or self.ui_task or self.ui_caller:
            raise RuntimeError("UI callback unavailable or reentrant")
        self.ui_task = (entry, args)
        self.block("ui", 1)

    def activity(self):
        # Do not count repeated malloc/free pairs as progress.
        return len(self.host.asset_reads), len(self.host.heap.sizes), self.host.heap.top

    def finish_frame(self, previous):
        # A pbuffer swap has no display vsync. Only advance the guest clock
        # for time not already consumed by the scheduler.
        self.now = max(self.now, previous + 1_000_000_000 // 60)

    def run(self, address=None):
        cpu = self.cpu
        self.pause = False
        if address is not None:
            if self.current.tid != 1:
                self.activate(self.threads[1])
            self.current.wait = None
            cpu.reg_write(UC_ARM64_REG_PC, address)
        else:
            self.activate(self.choose(self.cursor))
        # Time slicing is needed even without an explicit yield: the engine
        # spins on a child thread's atomic startup flag.
        # Parsing the vanilla UI can take several billion instructions in a
        # single tick. Both asset reads and heap activity can indicate progress.
        # World generation can load tens of thousands of assets without
        # yielding a single frame. Keep both a progress check and a hard cap.
        launch = self.host.jni.launch
        loading = address is None and launch and launch.world and not launch.done
        window, budget = (1024, 32768) if loading else (512, 8192)
        activity = self.activity()
        for step in range(budget):
            if step and step % window == 0:
                current = self.activity()
                if address is not None or current == activity:
                    break
                activity = current
            t = self.current
            if self.progress:
                self.progress(self.host)
            if t.resume_lock:
                addr, t.resume_lock = t.resume_lock, 0
                self.lock(addr)
            if not t.wait:
                t.slices += 1
                self.now += 500_000
                # A long readiness probe is throughput-oriented: give resource
                # workers a longer CPU turn between renders, never a fake tick.
                background = self.host.until_ready and t.tid > 2 and self.host.jni.ticks >= 180
                count = 8_000_000 if background else 500_000
                if self.block_budget is not None:
                    self.block_budget.value = count
                    count = 0
                cpu.emu_start(cpu.reg_read(UC_ARM64_REG_PC), self.stop_pc, count=count)
                if self.host.native_libc:
                    self.host.native_libc.check()
                if cpu.reg_read(UC_ARM64_REG_PC) == self.stop_pc:
                    if t.tid == 1:
                        t.wait = ("host", 0)
                        t.context = cpu.context_save()
                        if not self.ui_caller:
                            return
                        self.ui_caller.wait = None
                        self.activate(self.ui_caller)
                        self.ui_caller = None
                        continue
                    t.wait = ("exited", cpu.reg_read(UC_ARM64_REG_X0))
            t.context = cpu.context_save()
            if self.ui_task:
                self.ui_caller = t
                entry, args = self.ui_task
                self.ui_task = None
                self.activate(self.threads[1])
                self.current.wait = None
                for index, value in enumerate(args):
                    cpu.reg_write(UC_ARM64_REG_X0 + index, value)
                cpu.reg_write(UC_ARM64_REG_LR, self.stop_pc)
                cpu.reg_write(UC_ARM64_REG_PC, entry)
                continue
            if self.pause:
                # The host is not a time slice. Remember who polled, or every
                # resume selects thread 2 again and starves resource workers.
                self.cursor = t.tid
                self.activate(self.threads[1])
                return
            self.activate(self.choose())
        raise RuntimeError(
            f"guest scheduling budget reached after {step + 1} slices at tick {self.host.jni.ticks}"
        )

    def states(self):
        return {
            t.tid: {"entry": hex(t.entry), "name": t.name, "slices": t.slices, "wait": t.wait}
            for t in self.threads.values()
        }
