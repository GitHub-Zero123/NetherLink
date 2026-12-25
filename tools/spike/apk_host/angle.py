"""Optional Windows ANGLE backend. Only opaque guest handles cross the EGL ABI."""

import ctypes as ct
import struct
from pathlib import Path

from .adapters import MissingAdapter
from .arm64 import UC_ARM64_REG_S0, UC_ARM64_REG_SP, UC_ARM64_REG_X0

NONE = 0x3038
WIDTH, HEIGHT = 1280, 720
P = ct.c_void_p
I = ct.c_int32
S = ct.c_char_p

# None of the host DLL calls accept a raw guest pointer.
EGL = {
    "eglGetDisplay": (P, P),
    "eglInitialize": (I, P, P, P),
    "eglGetError": (I,),
    "eglChooseConfig": (I, P, P, P, I, P),
    "eglGetConfigAttrib": (I, P, P, I, P),
    "eglCreateContext": (P, P, P, P, P),
    "eglCreatePbufferSurface": (P, P, P, P),
    "eglMakeCurrent": (I, P, P, P, P),
    "eglQueryContext": (I, P, P, I, P),
    "eglQuerySurface": (I, P, P, I, P),
    "eglQueryString": (S, P, I),
    "eglSwapInterval": (I, P, I),
    "eglSwapBuffers": (I, P, P),
    "eglDestroyContext": (I, P, P),
    "eglDestroySurface": (I, P, P),
    "eglTerminate": (I, P),
    "eglReleaseThread": (I,),
    "eglWaitClient": (I,),
}


class Angle:
    def __init__(self, folder):
        folder = Path(folder).resolve(strict=True)
        self.gl = ct.WinDLL(str(folder / "libGLESv2.dll"))
        self.egl = ct.WinDLL(str(folder / "libEGL.dll"))
        for name, (result, *args) in EGL.items():
            fn = getattr(self.egl, name)
            fn.argtypes = args
            fn.restype = result
        self.gl.glGetString.argtypes = [I]
        self.gl.glGetString.restype = S
        self.gl.glReadPixels.argtypes = [I, I, I, I, I, I, P]
        self.gl.glReadPixels.restype = None
        self.handles = {0: None}
        self.display = None
        self.capture = True
        self.current_context = 0
        self.pending_errors = {}
        self.syncs = {}
        self.pack_buffers = {}
        self.frame = None
        self.client_arrays = {}
        self.info = {"swaps": 0}
        self.strings = {}

    def close(self):
        if self.display:
            self.egl.eglMakeCurrent(self.display, None, None, None)
            self.egl.eglTerminate(self.display)
            self.display = None
        self.egl.eglReleaseThread()

    def handle(self, h, value, *, fresh=False):
        if not value:
            return 0
        # ANGLE can reuse the same integer for a surface and a context, and
        # recycling order can change when a display is initialized again.
        if not fresh:
            for ref, obj in self.handles.items():
                if value == obj:
                    return ref
        ref = h.alloc(8)
        self.handles[ref] = value
        return ref

    def string(self, h, value):
        if not value:
            return 0
        if value not in self.strings:
            self.strings[value] = h.blob(value + b"\0")
        return self.strings[value]

    def attributes(self, h, addr, config=False):
        values = {}
        if addr:
            for i in range(64):
                (key,) = struct.unpack("<i", h.read(addr + i * 8, 4))
                if key == NONE:
                    break
                (value,) = struct.unpack("<i", h.read(addr + i * 8 + 4, 4))
                values[key] = value
            else:
                raise RuntimeError("unterminated EGL attributes")
        if config:
            values[0x3033] = 1  # EGL_SURFACE_TYPE: EGL_PBUFFER_BIT
        items = [v for pair in values.items() for v in pair] + [NONE]
        return (I * len(items))(*items)

    def integer(self, key):
        value = I()
        self.gl.glGetIntegerv(I(key), ct.byref(value))
        return value.value

    def preserve_errors(self):
        pending = self.pending_errors.setdefault(self.current_context, [])
        for _ in range(16):
            error = self.gl.glGetError()
            if not error:
                return
            if error not in (0x500, 0x501, 0x502, 0x506):
                raise RuntimeError(f"GL error before readback: {error:#x}")
            if error not in pending:
                pending.append(error)
            self.info["guest_gl_errors"] = self.info.get("guest_gl_errors", 0) + 1
        raise RuntimeError("GL error state did not clear")

    def dispatch(self, h, name, a, b, c, d):
        egl = self.egl
        obj = self.handles
        write = h.uc.mem_write
        if name == "eglGetDisplay" and not a:
            self.display = egl.eglGetDisplay(None)
            return self.handle(h, self.display)
        if name == "eglInitialize":
            major, minor = I(), I()
            ok = egl.eglInitialize(obj[a], ct.byref(major), ct.byref(minor))
            if ok:
                self.info["egl"] = f"{major.value}.{minor.value}"
                if b:
                    write(b, bytes(major))
                if c:
                    write(c, bytes(minor))
            return ok
        if name == "eglChooseConfig":
            count = I()
            size = min(d, 256) if c else 0
            configs = (P * size)() if c else None
            ok = egl.eglChooseConfig(obj[a], self.attributes(h, b, True), configs, size, ct.byref(count))
            if ok:
                write(h.uc.reg_read(UC_ARM64_REG_X0 + 4), bytes(count))
                if c:
                    for i in range(count.value):
                        write(c + i * 8, struct.pack("<Q", self.handle(h, configs[i])))
            return ok
        if name in ("eglQueryContext", "eglGetConfigAttrib", "eglQuerySurface"):
            value = I()
            ok = getattr(egl, name)(obj[a], obj[b], c, ct.byref(value))
            if ok:
                write(d, bytes(value))
            return ok
        if name == "eglCreateContext":
            return self.handle(
                h, egl.eglCreateContext(obj[a], obj[b], obj[c], self.attributes(h, d)), fresh=True
            )
        if name == "eglCreateWindowSurface" and c == h.window:
            attrs = (I * 5)(0x3057, WIDTH, 0x3056, HEIGHT, NONE)
            return self.handle(h, egl.eglCreatePbufferSurface(obj[a], obj[b], attrs), fresh=True)
        if name == "eglMakeCurrent":
            ok = egl.eglMakeCurrent(obj[a], obj[b], obj[c], obj[d])
            if ok:
                self.current_context = d
            if ok and d:
                for key, enum in (("renderer", 0x1F01), ("gles", 0x1F02)):
                    self.info[key] = self.gl.glGetString(enum).decode(errors="replace")
            return ok
        if name == "eglQueryString":
            return self.string(h, egl.eglQueryString(obj[a], b))
        if name == "eglSwapInterval":
            return egl.eglSwapInterval(obj[a], b)
        if name in ("eglDestroySurface", "eglDestroyContext", "eglSwapBuffers"):
            if name == "eglSwapBuffers":
                # glReadPixels is a host operation. Preserve any errors already
                # set by the guest for its own next glGetError call.
                self.preserve_errors()
                if not self.capture:
                    return egl.eglSwapBuffers(obj[a], obj[b])
                pixels = (ct.c_ubyte * (WIDTH * HEIGHT * 4))()
                # The fixed-size capture requires tightly packed client memory.
                pack = self.integer(0x88ED)
                read_fbo = self.integer(0x8CAA)
                try:
                    if pack:
                        self.gl.glBindBuffer(0x88EB, 0)
                    if read_fbo:
                        self.gl.glBindFramebuffer(0x8CA8, 0)
                    self.gl.glReadPixels(0, 0, WIDTH, HEIGHT, 0x1908, 0x1401, pixels)
                finally:
                    if read_fbo:
                        self.gl.glBindFramebuffer(0x8CA8, read_fbo)
                    if pack:
                        self.gl.glBindBuffer(0x88EB, pack)
                error = self.gl.glGetError()
                if error:
                    raise RuntimeError(f"GL error at readback: {error:#x}")
            ok = getattr(egl, name)(obj[a], obj[b])
            if ok and name == "eglDestroyContext":
                self.pending_errors.pop(b, None)
            if ok and name == "eglSwapBuffers":
                self.info["swaps"] += 1
                data = bytes(pixels)
                stride = WIDTH * 4
                self.frame = b"".join(
                    data[i : i + stride] for i in range(len(data) - stride, -1, -stride)
                )
                self.info["uniform"] = self.frame.count(self.frame[:4]) == WIDTH * HEIGHT
                self.info["rgba"] = list(self.frame[:4])
            return ok
        if name == "eglTerminate":
            ok = egl.eglTerminate(obj[a])
            if ok:
                self.display = None
            return ok
        if name in ("eglGetError", "eglWaitClient", "eglReleaseThread"):
            return getattr(egl, name)()
        if name == "glGetString":
            return self.string(h, self.gl.glGetString(a))
        if name == "eglGetProcAddress":
            symbol = h.text(a)
            if (
                symbol.isascii()
                and symbol.isalnum()
                and symbol.startswith("gl")
                and hasattr(self.gl, symbol)
            ):
                return h.trap(symbol)
            return 0
        if name == "glGetStringi":
            self.gl.glGetStringi.restype = S
            return self.string(h, self.gl.glGetStringi(I(a), I(b)))
        if name in ("glGetIntegerv", "glGetFloatv"):
            size = {
                0xD3A: 2,
                0xD33: 1,
                0xBA2: 4,
                0xC10: 4,
                0xC22: 4,
                0xC23: 4,
                0x846D: 2,
                0x846E: 2,
                0xB70: 2,
                0x8005: 4,
            }.get(a, 1)
            num_formats = {0x86A3: 0x86A2, 0x8DF8: 0x8DF9, 0x87FF: 0x87FE}
            if a in num_formats:
                count = I()
                self.gl.glGetIntegerv(I(num_formats[a]), ct.byref(count))
                size = count.value
            if not 0 <= size <= 4096:
                raise RuntimeError("invalid GL result size")
            values = (I * 4096)()
            getattr(self.gl, name)(I(a), values)
            if size:
                write(b, bytes(values)[: size * 4])
            return 0
        if name == "glGetError":
            pending = self.pending_errors.get(self.current_context)
            return pending.pop(0) if pending else self.gl.glGetError()
        floats = {
            "glClearColor": 4,
            "glClearDepthf": 1,
            "glBlendColor": 4,
            "glPolygonOffset": 2,
            "glDepthRangef": 2,
            "glLineWidth": 1,
        }
        if name in floats:
            count = floats[name]
            args = [
                ct.c_float.from_buffer_copy(struct.pack("<I", h.uc.reg_read(UC_ARM64_REG_S0 + i)))
                for i in range(count)
            ]
            getattr(self.gl, name)(*args)
            return 0
        state = {
            "glClear": 1,
            "glClearStencil": 1,
            "glViewport": 4,
            "glScissor": 4,
            "glEnable": 1,
            "glDisable": 1,
            "glFlush": 0,
            "glFinish": 0,
            "glReleaseShaderCompiler": 0,
            "glColorMask": 4,
            "glDepthMask": 1,
            "glDepthFunc": 1,
            "glStencilMask": 1,
            "glStencilMaskSeparate": 2,
            "glStencilFuncSeparate": 4,
            "glStencilOpSeparate": 4,
            "glFrontFace": 1,
            "glCullFace": 1,
            "glBindTexture": 2,
            "glGenerateMipmap": 1,
            "glActiveTexture": 1,
            "glBindFramebuffer": 2,
            "glBindRenderbuffer": 2,
            "glFramebufferRenderbuffer": 4,
            "glReadBuffer": 1,
            "glBindBuffer": 2,
            "glBlendFunc": 2,
            "glBlendFuncSeparate": 4,
            "glBlendEquationSeparate": 2,
            "glPixelStorei": 2,
            "glUseProgram": 1,
            "glCompileShader": 1,
            "glAttachShader": 2,
            "glDetachShader": 2,
            "glLinkProgram": 1,
            "glDeleteShader": 1,
            "glDeleteProgram": 1,
            "glUniform1i": 2,
            "glTexParameteri": 3,
            "glBindVertexArray": 1,
            "glEnableVertexAttribArray": 1,
            "glDisableVertexAttribArray": 1,
        }
        if name == "glPixelStorei" and (a & 0xFFFFFFFF) in (0xD02, 0xD03, 0xD04) and b:
            raise RuntimeError("non-contiguous GL pixel pack not supported")
        if name in state:
            getattr(self.gl, name)(*(I(x) for x in (a, b, c, d)[: state[name]]))
            return 0
        if name in (
            "glGenTextures",
            "glGenBuffers",
            "glGenFramebuffers",
            "glGenRenderbuffers",
            "glGenVertexArrays",
        ):
            if a > 4096:
                raise RuntimeError("GL object limit")
            ids = (I * a)()
            getattr(self.gl, name)(I(a), ids)
            write(b, bytes(ids))
            return 0
        if name == "glGetTexParameteriv" and b in (0x2800, 0x2801, 0x2802, 0x2803):
            value = I()
            self.gl.glGetTexParameteriv(I(a), I(b), ct.byref(value))
            write(c, struct.pack("<i", value.value))
            return 0
        if name == "glFenceSync":
            self.gl.glFenceSync.restype = P
            sync = self.gl.glFenceSync(I(a), I(b))
            if not sync:
                return 0
            ref = h.alloc(8)
            self.syncs[ref] = sync
            return ref
        if name == "glClientWaitSync":
            return self.gl.glClientWaitSync(P(self.syncs[a]), I(b), ct.c_uint64(min(c, 100_000_000)))
        if name == "glDeleteSync":
            if a:
                self.gl.glDeleteSync(P(self.syncs.pop(a)))
            return 0
        if name == "glIsSync":
            return int(a in self.syncs)
        if name == "glMapBufferRange" and a == 0x88EB and d == 1:
            # The guest maps a small read-only pixel buffer. Mirror the
            # driver bytes, never its pointer. Reuse storage across frames.
            buffer = self.integer(0x88ED)
            if not buffer or b + c > 64 << 20 or not c:
                raise RuntimeError("invalid guest pixel buffer range")
            self.gl.glMapBufferRange.restype = P
            mapped = self.gl.glMapBufferRange(I(a), ct.c_ssize_t(b), ct.c_ssize_t(c), I(d))
            if not mapped:
                return 0
            ref, size = self.pack_buffers.get(buffer, (0, 0))
            if c > size:
                ref = h.alloc(c)
                self.pack_buffers[buffer] = (ref, c)
            write(ref, ct.string_at(mapped, c))
            return ref
        if name == "glUnmapBuffer" and a == 0x88EB:
            return self.gl.glUnmapBuffer(I(a)) & 255
        if name == "glReadPixels":
            fmt, kind, offset = (h.uc.reg_read(UC_ARM64_REG_X0 + i) for i in (4, 5, 6))
            # Only the PBO path: last argument is a byte offset, never a host pointer.
            if (
                not self.integer(0x88ED)
                or (fmt, kind) != (0x1908, 0x1401)
                or offset != 0
                or c * d > 16 << 20
            ):
                raise RuntimeError("unsupported guest pixel readback")
            self.gl.glReadPixels(I(a), I(b), I(c), I(d), I(fmt), I(kind), None)
            return 0
        if name == "glBlitFramebuffer":
            # The last two GL integers occupy separate eight-byte AAPCS64 stack slots.
            dst = [h.uc.reg_read(UC_ARM64_REG_X0 + i) for i in range(4, 8)]
            mask, filtering = struct.unpack("<I4xI", h.read(h.uc.reg_read(UC_ARM64_REG_SP), 12))
            self.gl.glBlitFramebuffer(*(I(x) for x in (a, b, c, d, *dst, mask, filtering)))
            return 0
        if name == "glFramebufferTexture2D":
            level = h.uc.reg_read(UC_ARM64_REG_X0 + 4)
            self.gl.glFramebufferTexture2D(I(a), I(b), I(c), I(d), I(level))
            return 0
        if name == "glCheckFramebufferStatus":
            return self.gl.glCheckFramebufferStatus(I(a))
        if name == "glDrawBuffers" and a <= 16:
            self.gl.glDrawBuffers(I(a), S(h.read(b, 4 * a)))
            return 0
        if name == "glRenderbufferStorage":
            if c > 8192 or d > 8192 or c * d > 16 << 20:
                raise RuntimeError("guest renderbuffer storage limit")
            self.gl.glRenderbufferStorage(I(a), I(b), I(c), I(d))
            return 0
        if name == "glTexStorage2D":
            height = h.uc.reg_read(UC_ARM64_REG_X0 + 4) & 0xFFFFFFFF
            if d > 8192 or height > 8192 or d * height > 16 << 20:
                raise RuntimeError("guest texture storage limit")
            self.gl.glTexStorage2D(I(a), I(b), I(c), I(d), I(height))
            return 0
        if name in ("glTexImage2D", "glTexSubImage2D"):
            fifth, sixth, fmt, kind = (
                h.uc.reg_read(UC_ARM64_REG_X0 + i) & 0xFFFFFFFF for i in range(4, 8)
            )
            (ptr,) = struct.unpack("<Q", h.read(h.uc.reg_read(UC_ARM64_REG_SP), 8))
            full = name == "glTexImage2D"
            width, height = (d, fifth) if full else (fifth, sixth)
            if full and (sixth or c not in (0x1908, 0x8058)):
                raise RuntimeError("unsupported GL border or internal texture format")
            if fmt != 0x1908 or kind != 0x1401 or width * height > 16 << 20:
                raise RuntimeError(f"unsupported texture format {fmt:#x}/{kind:#x} {width}x{height}")
            # Never expose guest pointers to the driver, even as offsets into a PBO.
            for key in (0x88EF, 0xCF2, 0xCF3, 0xCF4, 0xCF5):
                value = I()
                self.gl.glGetIntegerv(I(key), ct.byref(value))
                if value.value not in ((1, 2, 4) if key == 0xCF5 else (0,)):
                    raise RuntimeError(f"non-contiguous GL unpack {key:#x}")
            data = None if full and not ptr else S(h.read(ptr, width * height * 4))
            getattr(self.gl, name)(I(a), I(b), I(c), I(d), I(fifth), I(sixth), I(fmt), I(kind), data)
            self.info["texture_uploads"] = self.info.get("texture_uploads", 0) + 1
            return 0
        if name == "glBufferData" and b <= 64 << 20:
            data = S(h.read(c, b)) if c else None
            self.gl.glBufferData(I(a), ct.c_ssize_t(b), data, I(d))
            return 0
        if name == "glBufferSubData" and c <= 64 << 20:
            self.gl.glBufferSubData(I(a), ct.c_ssize_t(b), ct.c_ssize_t(c), S(h.read(d, c)))
            return 0
        if (
            name
            in (
                "glDeleteBuffers",
                "glDeleteTextures",
                "glDeleteVertexArrays",
                "glDeleteFramebuffers",
                "glDeleteRenderbuffers",
            )
            and a <= 4096
        ):
            getattr(self.gl, name)(I(a), S(h.read(b, a * 4)))
            return 0
        if name == "glInvalidateFramebuffer" and b <= 32:
            self.gl.glInvalidateFramebuffer(I(a), I(b), S(h.read(c, 4 * b)))
            return 0
        if name == "glGetShaderPrecisionFormat":
            limits, precision = (I * 2)(), I()
            self.gl.glGetShaderPrecisionFormat(I(a), I(b), limits, ct.byref(precision))
            write(c, bytes(limits))
            write(d, bytes(precision))
            return 0
        if name == "glCreateShader":
            return self.gl.glCreateShader(I(a))
        if name == "glCreateProgram":
            return self.gl.glCreateProgram()
        if name == "glShaderSource" and 0 < b <= 64:
            sources = []
            for i in range(b):
                (addr,) = struct.unpack("<Q", h.read(c + i * 8, 8))
                length = struct.unpack("<i", h.read(d + i * 4, 4))[0] if d else -1
                if length > 1 << 20:
                    raise RuntimeError("shader too large")
                sources.append(h.cstr(addr) if length < 0 else h.read(addr, length))
            self.gl.glShaderSource(I(a), I(b), (S * b)(*sources), (I * b)(*map(len, sources)))
            return 0
        if name in ("glGetShaderiv", "glGetProgramiv"):
            value = (I * 3)()
            getattr(self.gl, name)(I(a), I(b), value)
            write(c, bytes(value)[: 12 if b == 0x8267 else 4])
            return 0
        if name in ("glGetShaderInfoLog", "glGetProgramInfoLog") and 0 < b <= 65536:
            text = ct.create_string_buffer(b)
            size = I()
            getattr(self.gl, name)(I(a), I(b), ct.byref(size), text)
            if c:
                write(c, bytes(size))
            write(d, text.raw[: size.value + 1])
            return 0
        if name in ("glGetUniformLocation", "glGetAttribLocation"):
            return getattr(self.gl, name)(I(a), S(h.cstr(b)))
        if name == "glBindAttribLocation":
            self.gl.glBindAttribLocation(I(a), I(b), S(h.cstr(c)))
            return 0
        if name in ("glGetActiveUniform", "glGetActiveAttrib") and 0 < c <= 65536:
            length, size, kind = I(), I(), I()
            buf = ct.create_string_buffer(c)
            getattr(self.gl, name)(
                I(a), I(b), I(c), ct.byref(length), ct.byref(size), ct.byref(kind), buf
            )
            if d:
                write(d, bytes(length))
            for i, data in enumerate((bytes(size), bytes(kind), buf.raw[: length.value + 1]), 4):
                write(h.uc.reg_read(UC_ARM64_REG_X0 + i), data)
            return 0
        if (
            name
            in (
                "glUniform1fv",
                "glUniform2fv",
                "glUniform3fv",
                "glUniform4fv",
                "glUniform1iv",
                "glUniform2iv",
                "glUniform3iv",
                "glUniform4iv",
                "glUniformMatrix4fv",
                "glUniformMatrix3fv",
            )
            and b <= 4096
        ):
            if name.startswith("glUniformMatrix"):
                stride = 64 if name == "glUniformMatrix4fv" else 36
                getattr(self.gl, name)(I(a), I(b), I(c), S(h.read(d, b * stride)))
            else:
                stride = int(name[-3]) * 4
                getattr(self.gl, name)(I(a), I(b), S(h.read(c, b * stride)))
            return 0
        if name == "glVertexAttribPointer":
            stride = h.uc.reg_read(UC_ARM64_REG_X0 + 4)
            address = h.uc.reg_read(UC_ARM64_REG_X0 + 5)
            key = (self.integer(0x85B5), a)
            if self.integer(0x8894):  # Bound GL_ARRAY_BUFFER: the last argument is a byte offset.
                if address > 64 << 20:
                    raise RuntimeError("invalid buffer offset")
                old = self.client_arrays.pop(key, None)
                if old:
                    self.gl.glDeleteBuffers(1, ct.byref(old[0]))
                self.gl.glVertexAttribPointer(I(a), I(b), I(c), I(d), I(stride), P(address))
            else:
                size = h.heap.remaining(address)
                if not 0 < size <= 16 << 20:
                    raise RuntimeError("unknown client vertex array extent")
                if key in self.client_arrays:
                    buffer = self.client_arrays[key][0]
                else:
                    buffer = I()
                    self.gl.glGenBuffers(1, ct.byref(buffer))
                self.gl.glBindBuffer(0x8892, buffer)
                self.gl.glVertexAttribPointer(I(a), I(b), I(c), I(d), I(stride), P())
                self.gl.glBindBuffer(0x8892, 0)
                self.client_arrays[key] = (buffer, address, size)
            return 0
        if name in ("glDrawElements", "glDrawArrays"):
            vao = self.integer(0x85B5)
            previous = self.integer(0x8894)
            for (array, index), (buffer, address, size) in self.client_arrays.items():
                if array == vao:
                    self.gl.glBindBuffer(0x8892, buffer)
                    self.gl.glBufferData(0x8892, ct.c_ssize_t(size), S(h.read(address, size)), 0x88E0)
            self.gl.glBindBuffer(0x8892, previous)
            if name == "glDrawElements":
                if not self.integer(0x8895) or d > 64 << 20:
                    raise RuntimeError("expected bound GL_ELEMENT_ARRAY_BUFFER")
                self.gl.glDrawElements(I(a), I(b), I(c), P(d))
            else:
                self.gl.glDrawArrays(I(a), I(b), I(c))
            self.info["draws"] = self.info.get("draws", 0) + 1
            return 0
        raise MissingAdapter(f"unimplemented graphics import {name}")
