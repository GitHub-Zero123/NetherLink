"""Exercise the actual nlk process, terminal and detached daemon on loopback only."""
import errno
import fcntl
import json
import os
from pathlib import Path
import pty
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unittest


NLK = Path(sys.argv.pop(1)).resolve()


class PosixCli(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="nlk cli 中文 ")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.link = self.root / "nlk-alias"
        self.link.symlink_to(NLK)
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            self.port = sock.getsockname()[1]
        self.env = dict(os.environ, HOME=str(self.root), NLK_LISTEN=f"nl+tcp://127.0.0.1:{self.port}",
                        TERM="xterm-256color", NLK_ADB=str(self.root / "fake adb"))
        for key in ("NLK_HOME", "NLK_JSON", "NO_COLOR"):
            self.env.pop(key, None)
        self.addCleanup(self.stop)

    def invoke(self, *args, status=0):
        proc = subprocess.run([self.link, *args, "--json"], env=self.env, capture_output=True, timeout=12)
        self.assertEqual(proc.returncode, status)
        self.assertEqual(proc.stderr, b"")
        self.assertEqual(len(proc.stdout.splitlines()), 1)
        return json.loads(proc.stdout)

    def stop(self):
        self.invoke("daemon", "stop")
        for _ in range(40):
            if not self.invoke("daemon", "status")["data"]["running"]:
                return
            time.sleep(0.05)
        self.fail("daemon did not stop")

    def test_autostart_and_pairing(self):
        self.assertFalse(self.invoke("daemon", "status")["data"]["running"])
        self.assertEqual(self.invoke("devices")["data"]["devices"], [])
        state = self.invoke("daemon", "status")["data"]
        home = self.root / ("Library/Application Support/NetherLink" if sys.platform == "darwin" else ".local/share/netherlink")
        self.assertEqual(Path(state["home"]).resolve(), home.resolve())
        self.assertEqual((home / "daemon.json").stat().st_mode & 0o077, 0)
        self.assertEqual(state["listen"], self.env["NLK_LISTEN"])
        pair = self.invoke("pair", status=10)
        self.assertEqual(pair["error"]["code"], "needs_user_action")
        self.assertRegex(pair["data"]["code"], r"^\d{6}$")
        self.assertIn(pair["data"]["address"], pair["error"]["message"])
        self.assertNotIn("window", pair["error"]["message"])
        plain = subprocess.run([self.link, "pair"], capture_output=True, env=self.env, timeout=5)
        self.assertEqual(plain.returncode, 10)
        self.assertNotIn(b"\x1b", plain.stderr)
        self.assertNotIn(b"netherlink://", plain.stderr)
        self.assertIn(b"Pairing code", plain.stderr)
        output = self.pair_terminal(120).decode()
        blocks = [line[9:-4] for line in output.splitlines() if line.startswith("\x1b[30;107m")]
        self.assertGreater(len(blocks), 10)
        # Reconstruct the first three rows of the top-left finder after the white quiet zone.
        self.assertFalse(blocks[0].strip() or blocks[1].strip())
        self.assertEqual(blocks[2][:11], "    █▀▀▀▀▀█")
        self.assertEqual(blocks[3][:11], "    █ ███ █")
        self.assertNotIn(b"\x1b", self.pair_terminal(20))
        wait_json = self.invoke("pair", "--wait", status=2)
        self.assertEqual(wait_json["error"]["code"], "invalid_argument")
        wait_tty = self.pair_terminal(120, extra_args=["--wait", "--timeout", "0.5"], status=5).decode()
        self.assertIn("\x1b[30;107m", wait_tty)
        self.stop()
        self.assertTrue(self.invoke("daemon", "start")["data"]["running"])
        self.assertTrue(self.invoke("daemon", "status")["data"]["running"])

    def pair_terminal(self, columns, extra_args=None, status=10):
        master, slave = pty.openpty()
        try:
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 60, columns, 0, 0))
            proc = subprocess.run([self.link, "pair", *(extra_args or [])], env=self.env,
                                  stdout=subprocess.PIPE, stderr=slave, timeout=5)
            self.assertEqual(proc.returncode, status)
            os.close(slave)
            slave = -1
            result = bytearray()
            while True:
                try:
                    chunk = os.read(master, 8192)
                except OSError as error:
                    if error.errno == errno.EIO:
                        break
                    raise
                if not chunk:
                    break
                result.extend(chunk)
            return bytes(result)
        finally:
            if slave >= 0:
                os.close(slave)
            os.close(master)

    def test_usb_uses_only_the_selected_executable(self):
        self.env["NLK_HOME"] = str(self.root / "test data")
        fake = Path(self.env["NLK_ADB"])
        fake.write_text("""#!/bin/sh
if [ "$1" = devices ]; then
  printf 'List of devices attached\\nlocal-test\\tdevice\\n'
elif [ "$1" = -s ] && [ "$2" = local-test ]; then
  case "$3" in
    reverse) exit 0 ;;
    shell) test "$#" -eq 4 && exit 0 ;;
  esac
else
  exit 3
fi
""")
        fake.chmod(0o700)
        result = self.invoke("pair", "--usb", "--serial", "local-test", status=10)
        self.assertTrue(result["data"]["usb"]["devices"][0]["sent"])
        self.assertTrue((self.root / "test data" / "daemon.json").is_file())
        self.assertTrue(self.invoke("usb", "off")["ok"])


if __name__ == "__main__":
    unittest.main()
