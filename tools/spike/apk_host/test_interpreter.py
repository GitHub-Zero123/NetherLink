"""Check guest-only ABI inspection, without loading a game or a Python library."""

import struct
import unittest

from .interpreter import inspect_interpreter
from .runtime import Host


class InterpreterTests(unittest.TestCase):
    def test_requires_sys_modules_identity(self):
        h = Host()

        def string(text):
            return h.blob(struct.pack("<4QI", 1, 1, len(text), 37, 0) + text + b"\0")

        def dictionary(entries):
            table = b"".join(struct.pack("<3Q", 37, key, value) for key, value in entries)
            address = h.blob(table.ljust(8 * 24, b"\0"))
            return h.blob(struct.pack("<6Q", 1, 2, len(entries), len(entries), 7, address))

        key = string(b"sys")
        sys = h.alloc(24)
        module = h.blob(struct.pack("<3Q", 1, 3, 0))
        modules = dictionary(
            [(key, sys), (string(b"clientlevel"), module), (string(b"world"), 0xFFFFFFFFFFFFFFFF)]
        )
        fields = dictionary(
            [
                (string(b"modules"), modules),
                (string(b"platform"), string(b"android")),
                (string(b"version"), string(b"2.7.13 (private build details)")),
            ]
        )
        h.uc.mem_write(sys, struct.pack("<3Q", 1, 3, fields))
        self.assertEqual(
            inspect_interpreter(h),
            {"platform": "android", "version": "2.7.13", "loaded": ["clientlevel"]},
        )
        # Leave a plausible sys module and its string data in the arena, but
        # point its modules field at a different table without a back-link.
        other = dictionary([(key, module)])
        h.uc.mem_write(fields + 40, h.read(other + 40, 8))
        self.assertIsNone(inspect_interpreter(h))

    def test_plain_text_is_not_evidence(self):
        h = Host()
        h.blob(b"sys\0android\0clientlevel\0version\x002.7.13\0")
        self.assertIsNone(inspect_interpreter(h))
