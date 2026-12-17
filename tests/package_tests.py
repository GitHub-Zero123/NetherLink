"""The release ZIP is an allowlist, even when reusing an existing output directory."""
import struct
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from tools.release import package


class ReleasePackageTests(unittest.TestCase):
    def test_mac_arch_and_executable_zip_without_android(self):
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'input'
            for cpu, arch in ((0x0100000c, 'arm64'), (0x01000007, 'x86_64')):
                binary.write_bytes(struct.pack('<8I', 0xfeedfacf, cpu, 0, 2, 0, 0, 0, 0))
                self.assertEqual(package.macos_arch(binary), arch)
                name = 'NetherLink-0.0.0-macos-' + arch
                archive = package.package_files(tmp, name, package.release_files('0.0.0', binary))
                with zipfile.ZipFile(archive) as z:
                    info = z.getinfo(name + '/nlk')
                    self.assertEqual(info.create_system, 3)
                    self.assertEqual((info.external_attr >> 16) & 0o777, 0o755)
                    self.assertEqual(z.read(info), binary.read_bytes())
                    self.assertFalse(any(p.endswith(('.exe', '.apk')) for p in z.namelist()))
                    self.assertEqual(z.read(name + '/使用教程.md'),
                                     (Path(package.ROOT) / 'docs/macos.md').read_bytes())

    def test_only_declared_files_ship(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            exe, apk = root / 'nlk.exe', root / 'app-release.apk'
            exe.write_bytes(b'cli')
            apk.write_bytes(b'apk')
            files = package.release_files('0.0.0', exe, apk)
            name = 'NetherLink-0.0.0-win64'
            stage = root / name
            stage.mkdir()
            for extra in ('nlk.pdb', 'cli_tests.exe', 'keystore.properties', 'debug.log'):
                (stage / extra).write_text('never ship')
            archive = package.package_files(tmp, name, files)
            with zipfile.ZipFile(archive) as z:
                self.assertIsNone(z.testzip())
                self.assertCountEqual(z.namelist(), [name + '/' + path for path in files])
                self.assertEqual(z.read(name + '/nlk.exe'), b'cli')
                self.assertEqual(z.read(name + '/NetherLink-0.0.0.apk'), b'apk')
                self.assertIn(name + '/licenses/zstd-LICENSE.txt', z.namelist())
                self.assertIn(name + '/licenses/zxing-Apache-2.0.txt', z.namelist())
                self.assertIn(name + '/更新日志.md', z.namelist())
            self.assertTrue((stage / 'debug.log').exists())


if __name__ == '__main__':
    unittest.main()
