"""The release ZIP is an allowlist, even when reusing an existing output directory."""
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from tools.release import package


class ReleasePackageTests(unittest.TestCase):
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
