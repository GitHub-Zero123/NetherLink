#!/usr/bin/env python3
"""构建并打包 NetherLink：Windows 发布包或 macOS 独立 CLI。

    python tools/release/package.py [--vcvars "<vcvars64.bat>"] [--java-home <JDK 17>] [--output-dir dist] [--skip-build] [--allow-debug-signing]
    python3 tools/release/package.py [--macos-binary <nlk>] [--output-dir dist]

macOS 上默认使用 macos-release 预设；只打包 nlk、文档与许可证，无需 Android SDK。
Windows 包内：nlk.exe 和桌面工作台 nlk-gui.exe（Release，静态 CRT，不需要 VC 运行库）、NetherLink-<版本>.apk（release：R8 压缩、发布密钥签名）、
使用教程.md、AI使用说明.md（与 nlk guide 相同）、更新日志.md、游戏自动化文档、licenses/（第三方许可证）。
旁边生成 SHA256SUMS.txt。

APK 必须用发布密钥签名（见 android/app/build.gradle.kts 的签名说明）；用调试密钥签名的只能加 --allow-debug-signing
打成测试包，文件名带 -debugsigned。
"""

import argparse
import glob
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import zipfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))


def fail(message):
    print('error: ' + message, file=sys.stderr)
    sys.exit(1)


def run(command, cwd=ROOT, env=None, shell=False):
    print('> ' + (command if isinstance(command, str) else ' '.join(command)))
    sys.stdout.flush()
    result = subprocess.run(command, cwd=cwd, env=env, shell=shell)
    if result.returncode != 0:
        fail('command failed with exit code %d' % result.returncode)


def version():
    cmake = open(os.path.join(ROOT, 'CMakeLists.txt'), encoding='utf-8').read()
    gradle = open(os.path.join(ROOT, 'android', 'app', 'build.gradle.kts'), encoding='utf-8').read()
    cmake_version = re.search(r'project\(\s*NetherLink\s+VERSION\s+([0-9.]+)', cmake).group(1)
    apk_version = re.search(r'versionName\s*=\s*"([^"]+)"', gradle).group(1)
    if cmake_version != apk_version:
        fail('version mismatch: CMakeLists.txt %s, build.gradle.kts %s' % (cmake_version, apk_version))
    return cmake_version


def android_sdk():
    sdk = os.environ.get('ANDROID_HOME') or os.environ.get('ANDROID_SDK_ROOT')
    local = os.path.join(ROOT, 'android', 'local.properties')
    if not sdk and os.path.isfile(local):
        for line in open(local, encoding='utf-8'):
            if line.startswith('sdk.dir='):
                sdk = line.split('=', 1)[1].strip().replace('\\:', ':').replace('\\\\', '\\')
    if not sdk or not os.path.isdir(sdk):
        fail('Android SDK not found: set ANDROID_HOME or sdk.dir in android/local.properties')
    return sdk


def build_host(vcvars):
    steps = 'cmake --preset x64-msvc-release && cmake --build --preset x64-msvc-release --target nlk nlk_gui'
    if vcvars:
        run('call "%s" >nul && %s' % (vcvars, steps), shell=True)
    elif shutil.which('cl'):
        run(steps, shell=True)
    else:
        fail('MSVC is not on PATH: run from an "x64 Native Tools" prompt or pass --vcvars <path to vcvars64.bat>')


def build_apk(java_home):
    env = dict(os.environ)
    if java_home:
        env['JAVA_HOME'] = java_home
    android = os.path.join(ROOT, 'android')
    # 用完整路径：有的环境不从当前目录查找可执行文件（NoDefaultCurrentDirectoryInExePath）。
    run(['cmd', '/c', os.path.join(android, 'gradlew.bat'), ':app:assembleRelease'], cwd=android, env=env)


def signer_of(apk):
    tools = sorted(glob.glob(os.path.join(android_sdk(), 'build-tools', '*', 'apksigner.bat')))
    if not tools:
        fail('apksigner not found in the Android SDK build-tools')
    result = subprocess.run(['cmd', '/c', tools[-1], 'verify', '--print-certs', apk], capture_output=True, text=True)
    if result.returncode != 0:
        fail('the APK is not signed correctly:\n' + result.stdout + result.stderr)
    dn = re.search(r'certificate DN: (.+)', result.stdout)
    digest = re.search(r'certificate SHA-256 digest: ([0-9a-f]+)', result.stdout)
    return (dn.group(1).strip() if dn else '?'), (digest.group(1) if digest else '?')


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def macos_arch(binary):
    # 读取产物本身，不把交叉编译的程序误标为打包机的架构。
    with open(binary, 'rb') as f:
        header = f.read(32)
    if len(header) == 32:
        magic, cpu, _, kind = struct.unpack_from('<4I', header)
        if magic == 0xfeedfacf and kind == 2:
            arch = {0x0100000c: 'arm64', 0x01000007: 'x86_64'}.get(cpu)
            if arch:
                return arch
    fail('expected a single-architecture arm64 or x86_64 Mach-O executable: ' + str(binary))


def release_files(ver, nlk, apk=None, gui=None):
    # 包内路径是白名单，不遍历构建目录、文档目录或上次解压留下的文件。
    files = {
        '使用教程.md': os.path.join(ROOT, 'docs', '使用教程.md' if apk else 'macos.md'),
        'AI使用说明.md': os.path.join(ROOT, 'docs', 'agents.md'),
        '更新日志.md': os.path.join(ROOT, 'CHANGELOG.md'),
        'docs/automation.md': os.path.join(ROOT, 'docs', 'automation.md'),
        'licenses/THIRD_PARTY_NOTICES.md': os.path.join(ROOT, 'THIRD_PARTY_NOTICES.md'),
        'licenses/zstd-LICENSE.txt': os.path.join(ROOT, 'third_party', 'zstd', 'LICENSE'),
        'licenses/asio-LICENSE_1_0.txt': os.path.join(ROOT, 'external', 'MCDevLink', 'third_party', 'asio', 'LICENSE_1_0.txt'),
        'licenses/nlohmann-json-LICENSE.MIT.txt': os.path.join(ROOT, 'external', 'MCDevLink', 'third_party', 'nlohmann', 'LICENSE.MIT'),
    }
    if apk:
        files['nlk.exe'] = nlk
        files['NetherLink-%s.apk' % ver] = apk
        files['licenses/zxing-Apache-2.0.txt'] = os.path.join(ROOT, 'third_party', 'licenses', 'Apache-2.0.txt')
        files['nlk-gui.exe'] = gui
        rmlui = os.path.join(ROOT, 'third_party', 'RmlUi')
        files['licenses/RmlUi.txt'] = os.path.join(rmlui, 'LICENSE.txt')
        files['licenses/RmlUi-containers.txt'] = os.path.join(rmlui, 'Include', 'RmlUi', 'Core', 'Containers', 'LICENSE.txt')
        files['licenses/VulkanMemoryAllocator.txt'] = os.path.join(rmlui, 'Backends', 'RmlUi_Vulkan', 'LICENSE.txt')
        files['licenses/FreeType.txt'] = os.path.join(ROOT, 'third_party', 'freetype', 'docs', 'FTL.TXT')
    else:
        files['nlk'] = nlk
    return files


def package_files(dist, name, files):
    stage = os.path.join(dist, name)
    for relative, source in files.items():
        target = os.path.join(stage, relative)
        os.makedirs(os.path.dirname(target), exist_ok=True)
        shutil.copy2(source, target)

    # 文件直接放在 zip 根目录：Windows 的"全部解压缩"、WinRAR 等"解压到 <zip 名>\"会先按包名建文件夹，
    # 包里再套一层同名文件夹就成了 <包名>\<包名>\nlk.exe。dist/<包名>/ 只是本地的展开副本。
    archive = os.path.join(dist, name + '.zip')
    with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for relative in sorted(files):
            path = os.path.join(stage, relative)
            if relative == 'nlk':
                # Windows 交叉打包也要保留可执行位；不能依赖宿主的文件模式。
                info = zipfile.ZipInfo.from_file(path, relative)
                info.create_system = 3
                info.external_attr = 0o100755 << 16
                with open(path, 'rb') as binary:
                    z.writestr(info, binary.read(), zipfile.ZIP_DEFLATED, compresslevel=9)
            else:
                z.write(path, relative)
    return archive


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--vcvars', help='vcvars64.bat, when not running from an x64 Native Tools prompt')
    parser.add_argument('--java-home', help='JDK 17 for Gradle (default: JAVA_HOME)')
    parser.add_argument('--output-dir', help='Package directory (default: dist, or dist/macos-<arch>)')
    parser.add_argument('--macos-binary', help='Package an existing single-architecture macOS nlk without building')
    parser.add_argument('--skip-build', action='store_true', help='package the existing build outputs')
    parser.add_argument('--allow-debug-signing', action='store_true', help='package a debug-signed APK as a test build')
    args = parser.parse_args()

    ver = version()
    dist = os.path.join(ROOT, 'dist')
    apk = gui = None
    debug_signed = False
    if sys.platform == 'darwin' or args.macos_binary:
        if not args.macos_binary and not args.skip_build:
            run(['cmake', '--preset', 'macos-release'])
            run(['cmake', '--build', '--preset', 'macos-release', '--target', 'nlk'])
        nlk = args.macos_binary or os.path.join(ROOT, 'build', 'macos-release', 'src', 'host', 'cli', 'nlk')
        if not os.path.isfile(nlk):
            fail('missing macOS binary: ' + nlk)
        target = 'macos-' + macos_arch(nlk)
        dist = os.path.join(dist, target)
        products = ['nlk']
    else:
        if not args.skip_build:
            build_host(args.vcvars)
            build_apk(args.java_home)
        built = os.path.join(ROOT, 'build', 'x64-msvc-release', 'src', 'host', 'cli')
        nlk, gui = os.path.join(built, 'nlk.exe'), os.path.join(built, 'nlk-gui.exe')
        apk = os.path.join(ROOT, 'android', 'app', 'build', 'outputs', 'apk', 'release', 'app-release.apk')
        for path in (nlk, gui, apk):
            if not os.path.isfile(path):
                fail('missing build output: ' + path)
        dn, cert = signer_of(apk)
        debug_signed = 'CN=Android Debug' in dn
        if debug_signed and not args.allow_debug_signing:
            fail('the release APK is signed with the debug key (%s). Configure android/keystore.properties '
                 '(see android/app/build.gradle.kts), or pass --allow-debug-signing for a test build' % dn)
        target = 'win64-debugsigned' if debug_signed else 'win64'
        products = ['nlk.exe', 'nlk-gui.exe', 'NetherLink-%s.apk' % ver]

    name = 'NetherLink-%s-%s' % (ver, target)
    dist = os.path.abspath(args.output_dir or dist)
    stage = os.path.join(dist, name)
    archive = package_files(dist, name, release_files(ver, nlk, apk, gui))

    sums = os.path.join(dist, 'SHA256SUMS.txt')
    with open(sums, 'w', encoding='utf-8') as f:
        for path in [archive] + [os.path.join(stage, p) for p in products]:
            f.write('%s  %s\n' % (sha256(path), os.path.relpath(path, dist).replace('\\', '/')))

    print('\npackage:  %s (%.1f MB)' % (archive, os.path.getsize(archive) / 1e6))
    if apk:
        print('apk:      %.1f MB, signed by %s' % (os.path.getsize(apk) / 1e6, dn))
        print('cert:     SHA-256 %s' % cert)
    print('sums:     %s' % sums)
    if debug_signed:
        print('WARNING: debug-signed test build: testers who later install a release-signed APK must uninstall this one first')


if __name__ == '__main__':
    main()
