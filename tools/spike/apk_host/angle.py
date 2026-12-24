"""Optional Windows ANGLE backend. Only opaque guest handles cross the EGL ABI."""

import ctypes as ct
import struct
from pathlib import Path

from unicorn.arm64_const import UC_ARM64_REG_S0, UC_ARM64_REG_X0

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
        self.frame = None
        self.info = {"swaps": 0}
        self.strings = {}

    def close(self):
        if self.display:
            self.egl.eglMakeCurrent(self.display, None, None, None)
            self.egl.eglTerminate(self.display)
            self.display = None
        self.egl.eglReleaseThread()

    def handle(self, h, value):
        if not value:
            return 0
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
            return self.handle(h, egl.eglCreateContext(obj[a], obj[b], obj[c], self.attributes(h, d)))
        if name == "eglCreateWindowSurface" and c == h.window:
            attrs = (I * 5)(0x3057, WIDTH, 0x3056, HEIGHT, NONE)
            return self.handle(h, egl.eglCreatePbufferSurface(obj[a], obj[b], attrs))
        if name == "eglMakeCurrent":
            ok = egl.eglMakeCurrent(obj[a], obj[b], obj[c], obj[d])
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
                pixels = (ct.c_ubyte * (WIDTH * HEIGHT * 4))()
                # The fixed-size capture requires tightly packed client memory.
                self.gl.glReadPixels(0, 0, WIDTH, HEIGHT, 0x1908, 0x1401, pixels)
                error = self.gl.glGetError()
                if error:
                    raise RuntimeError(f"GL error at readback: {error:#x}")
            ok = getattr(egl, name)(obj[a], obj[b])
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
            return self.gl.glGetError()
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
            "glActiveTexture": 1,
            "glBindFramebuffer": 2,
            "glBindRenderbuffer": 2,
            "glBindBuffer": 2,
            "glBlendFunc": 2,
            "glBlendFuncSeparate": 4,
            "glBlendEquationSeparate": 2,
            "glPixelStorei": 2,
            "glUseProgram": 1,
            "glTexParameteri": 3,
            "glBindVertexArray": 1,
            "glEnableVertexAttribArray": 1,
            "glDisableVertexAttribArray": 1,
        }
        if name == "glPixelStorei" and (a & 0xFFFFFFFF) in (0xD02, 0xD03, 0xD04) and b:
            raise RuntimeError("non-contiguous GL pixel pack not supported")
        if name == "glBindBuffer" and (a & 0xFFFFFFFF) == 0x88EB and b:
            raise RuntimeError("GL pixel pack buffers not supported")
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
        raise RuntimeError(f"unimplemented graphics import {name}")
