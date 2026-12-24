"""Guest-only pipes and level-triggered descriptor polling. No Windows sockets."""

import struct


class Polling:
    def __init__(self, host):
        self.host = host
        self.pipes = {}
        self.epolls = {}
        self.next_fd = 10
        self.waiters = {}

    def error(self, code):
        self.host.uc.mem_write(self.host.scheduler.current.errno, struct.pack("<i", code))
        return -1

    def ready(self, fd, events):
        if fd < 0:
            return 0
        if fd in self.pipes:
            return events & 1 if self.pipes[fd] else 0
        if fd - 1 in self.pipes:
            return events & 4
        return 32  # POLLNVAL

    def poll(self, addr, count):
        h = self.host
        n = 0
        for i in range(count):
            fd, events, _ = struct.unpack("<ihh", h.read(addr + 8 * i, 8))
            mask = self.ready(fd, events)
            h.uc.mem_write(addr + 8 * i + 6, struct.pack("<h", mask))
            n += bool(mask)
        return n

    def epoll(self, fd, addr, count):
        n = 0
        for source, (mask, token) in self.epolls[fd].items():
            ready = self.ready(source, mask)
            if ready:
                self.host.uc.mem_write(addr + n * 16, struct.pack("<I4xQ", ready, token))
                n += 1
                if n == count:
                    break
        return n

    def wait(self, query, timeout):
        result = query()
        timeout &= 0xFFFFFFFF
        if result or not timeout:
            return result
        sched = self.host.scheduler
        if timeout < 0x80000000:
            sched.current.deadline = sched.now + timeout * 10**6
        self.waiters[sched.current.tid] = query
        sched.block("io", 0)
        return 0

    def notify(self):
        for tid, query in list(self.waiters.items()):
            thread = self.host.scheduler.threads[tid]
            if thread.wait != ("io", 0):
                del self.waiters[tid]
                continue
            result = query()
            if result:
                thread.wait = None
                thread.deadline = None
                thread.io_result = result
                del self.waiters[tid]

    def dispatch(self, name, a, b, c, d):
        h = self.host
        write = h.uc.mem_write
        if name == "pipe":
            if self.next_fd >= 98:
                return self.error(24)
            fd = self.next_fd
            self.next_fd += 2
            self.pipes[fd] = bytearray()
            write(a, struct.pack("<ii", fd, fd + 1))
            return 0
        if name == "write" and a - 1 in self.pipes:
            buf = self.pipes[a - 1]
            if c + len(buf) > 65536:
                return self.error(11)
            buf.extend(h.read(b, c))
            self.notify()
            return c
        if name == "read" and a in self.pipes:
            buf = self.pipes[a]
            if not c:
                return 0
            if not buf:
                return self.error(11)
            data = bytes(buf[:c])
            write(b, data)
            del buf[: len(data)]
            if a in (fd for _, fd in h.fd_sources):
                h.events.append((h.thread, a, data.hex()))
            return len(data)
        if name == "poll" and b <= 128:
            return self.wait(lambda: self.poll(a, b), c)
        if name in ("epoll_create", "epoll_create1"):
            fd = max([10000, *self.epolls]) + 1
            self.epolls[fd] = {}
            return fd
        if name == "epoll_ctl" and a in self.epolls:
            watch = self.epolls[a]
            if b == 1 and c in watch:
                return self.error(17)
            if b in (2, 3) and c not in watch:
                return self.error(2)
            if b == 2:
                del watch[c]
                return 0
            if b in (1, 3):
                if c not in self.pipes and c - 1 not in self.pipes:
                    return self.error(9)
                # arm64 epoll_event has 4 bytes of padding before epoll_data_t.
                mask, token = struct.unpack("<I4xQ", h.read(d, 16))
                if mask & 0xC0000000:
                    raise RuntimeError("edge/one-shot epoll not implemented")
                watch[c] = (mask, token)
                return 0
        if name == "epoll_wait" and a in self.epolls and c:
            return self.wait(lambda: self.epoll(a, b, c), d)
        if name == "close" and a in self.epolls:
            del self.epolls[a]
            return 0
        raise RuntimeError(f"unsupported guest {name} fd={a}")
