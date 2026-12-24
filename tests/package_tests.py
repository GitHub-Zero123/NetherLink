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
                    info = z.getinfo('nlk')
                    self.assertEqual(info.create_system, 3)
                    self.assertEqual((info.external_attr >> 16) & 0o777, 0o755)
                    self.assertEqual(z.read(info), binary.read_bytes())
                    self.assertFalse(any(p.endswith(('.exe', '.apk')) for p in z.namelist()))
                    self.assertFalse(any('RmlUi' in p or 'FreeType' in p for p in z.namelist()))
                    self.assertEqual(z.read('使用教程.md'),
                                     (Path(package.ROOT) / 'docs/macos.md').read_bytes())

    def test_only_declared_files_ship(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            exe, gui, apk = root / 'nlk.exe', root / 'nlk-gui.exe', root / 'app-release.apk'
            exe.write_bytes(b'cli')
            gui.write_bytes(b'gui')
            apk.write_bytes(b'apk')
            files = package.release_files('0.0.0', exe, apk, gui)
            name = 'NetherLink-0.0.0-win64'
            stage = root / name
            stage.mkdir()
            for extra in ('nlk.pdb', 'cli_tests.exe', 'keystore.properties', 'debug.log'):
                (stage / extra).write_text('never ship')
            archive = package.package_files(tmp, name, files)
            with zipfile.ZipFile(archive) as z:
                self.assertIsNone(z.testzip())
                # 文件在 zip 根目录，不再套一层包名文件夹（解压时不会出现 <包名>\<包名>\）
                self.assertCountEqual(z.namelist(), list(files))
                self.assertFalse(any(p.startswith(name + '/') for p in z.namelist()))
                self.assertEqual(z.read('nlk.exe'), b'cli')
                self.assertEqual(z.read('nlk-gui.exe'), b'gui')
                self.assertIn('licenses/RmlUi.txt', z.namelist())
                self.assertEqual(z.read('NetherLink-0.0.0.apk'), b'apk')
                self.assertIn('licenses/zstd-LICENSE.txt', z.namelist())
                self.assertIn('licenses/zxing-Apache-2.0.txt', z.namelist())
                self.assertIn('更新日志.md', z.namelist())
            self.assertTrue((stage / 'debug.log').exists())


if __name__ == '__main__':
    unittest.main()
