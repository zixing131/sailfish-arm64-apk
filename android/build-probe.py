#!/usr/bin/env python3
"""使用 Android SDK 和 JDK 构建仅供本地测试的 ARM64 启动探针 APK。"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import io
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import zipfile

ROOT = Path(__file__).resolve().parent
WORK = ROOT / '.probe-build'
ARM64_LIB = 'lib/arm64-v8a/libqemu_probe.so'
TERMUX = 'https://packages.termux.dev/apt/termux-main/'
MIN_API = '28'


sys.path.insert(0, str(ROOT.parent / 'guest'))
from virt_fixture import ALPINE, fetch, guest_files, phone_overlay, update_phone_init, virgl_overlay


def deb_payload(data):
    if not data.startswith(b'!<arch>\n'):
        raise ValueError('not a Debian archive')
    offset = 8
    while offset + 60 <= len(data):
        size = int(data[offset + 48:offset + 58])
        begin = offset + 60
        if data[offset:offset + 16].startswith(b'data.tar'):
            return tarfile.open(fileobj=io.BytesIO(data[begin:begin + size]), mode='r:*')
        offset = begin + size + size % 2
    raise ValueError('missing data tar in Debian archive')


def verify_elf(binary, name):
    if binary[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', binary, 18)[0] != 183:
        raise ValueError(f'not a little-endian ARM64 ELF: {name}')
    phoff, = struct.unpack_from('<Q', binary, 32)
    entsize, count = struct.unpack_from('<HH', binary, 54)
    for i in range(count):
        kind, _, offset, vaddr, _, _, _, align = struct.unpack_from('<II6Q', binary, phoff + i * entsize)
        if kind == 1 and (align < 16384 or (vaddr - offset) % 16384):
            raise ValueError(f'ELF load segment is not 16 KiB aligned: {name}')


def runtime_libraries(mirror):
    def bundle(row):
        digest, path, *members = row.split()
        with deb_payload(fetch(WORK / 'cache', mirror, path, digest)) as tar:
            items = {}
            for member in members:
                name = member.rsplit('/', 1)[-1]
                binary = tar.extractfile('./data/data/com.termux/files/usr/' + member).read()
                verify_elf(binary, name)
                target = ARM64_LIB if member == 'bin/qemu-system-aarch64' else f'qemu-libs/{name}'
                items[target] = binary
            return items

    lines = (ROOT / 'probe-packages.lock').read_text(encoding='utf-8').splitlines()
    with ThreadPoolExecutor(max_workers=8) as pool:
        files = {}
        for items in pool.map(bundle, (line for line in lines if line and not line.startswith('#'))):
            if files.keys() & items.keys():
                raise ValueError('duplicate QEMU library in package lock')
            files.update(items)
    if ARM64_LIB not in files:
        raise ValueError('missing QEMU executable in package lock')
    return files


def reuse_vm(apk, base, expected, image):
    # Only reuse the explicitly pinned runtime, never an old manifest, DEX or signing metadata.
    with base.open('rb') as source:
        digest = hashlib.sha256()
        for data in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(data)
        if digest.hexdigest() != expected.lower():
            raise ValueError('base APK SHA-256 mismatch')
        source.seek(0)
        with zipfile.ZipFile(source) as old:
            files = [ARM64_LIB, 'lib/arm64-v8a/libqemu_virgl.so', 'lib/arm64-v8a/libsfos_gpu.so',
                     'qemu-libs/libepoxy.so', 'qemu-libs/libvirglrenderer.so', 'assets/Image',
                     'assets/probe.cpio.gz', 'assets/phone-overlay.cpio.gz', 'assets/virgl.cpio.gz']
            if image:
                apk.write(image, 'assets/sailfish.zip', zipfile.ZIP_STORED)
            else:
                files.append('assets/sailfish.zip')
            for row in (ROOT / 'probe-packages.lock').read_text(encoding='utf-8').splitlines():
                if row and not row.startswith('#'):
                    files.extend('qemu-libs/' + Path(name).name for name in row.split()[2:] if name.startswith('lib/'))
            for name in files:
                if name == 'assets/phone-overlay.cpio.gz':
                    apk.writestr(name, update_phone_init(old.read(name)))
                elif name.startswith('assets/'):
                    with old.open(name) as src, apk.open(name, 'w') as dst:
                        shutil.copyfileobj(src, dst, 1024 * 1024)
                else:
                    data = old.read(name)
                    verify_elf(data, name)
                    apk.writestr(name, data, zipfile.ZIP_DEFLATED if name.startswith('lib/') else zipfile.ZIP_STORED)


def add_vm(apk, args):
    kernel, initrd = guest_files(WORK / 'cache', args.alpine_mirror, ROOT / 'probe-init.sh',
                                 ('evdev.ko.gz', 'virtio_input.ko.gz', 'virtio-gpu.ko.gz'), 'sys')
    apk.writestr('assets/Image', kernel, zipfile.ZIP_DEFLATED)
    apk.writestr('assets/probe.cpio.gz', initrd, zipfile.ZIP_DEFLATED)
    apk.writestr('assets/phone-overlay.cpio.gz', phone_overlay(WORK / 'cache', args.alpine_mirror), zipfile.ZIP_DEFLATED)

    if args.image:
        apk.write(args.image, 'assets/sailfish.zip', zipfile.ZIP_STORED)
    if args.virgl:
        host = args.virgl / 'host'
        gpu = host / 'libsfos_gpu.so'
        if gpu.is_file():
            data = gpu.read_bytes()
            verify_elf(data, gpu.name)
            if b'sfos_present' not in data or b'GpuFrames_receive' not in data:
                raise ValueError('invalid GPU transport library')
            apk.writestr('lib/arm64-v8a/' + gpu.name, data, zipfile.ZIP_DEFLATED)
        for name in ['libqemu_virgl.so', 'libepoxy.so', 'libvirglrenderer.so']:
            binary = (host / name).read_bytes()
            verify_elf(binary, name)
            if name == 'libqemu_virgl.so':
                if not all(marker in binary for marker in (b'SFOS_VIRGL_SCANOUT', b'virtio-gpu-gl-pci', b'SFOS_HOST_GL')):
                    raise ValueError('QEMU does not include the Android VirGL backend')
                if gpu.is_file() and b'libsfos_gpu.so' not in binary:
                    raise ValueError('rebuild VirGL QEMU with the hardware buffer transport')
                apk.writestr('lib/arm64-v8a/' + name, binary, zipfile.ZIP_DEFLATED)
            else:
                apk.writestr('qemu-libs/' + name, binary, zipfile.ZIP_STORED)
        apk.writestr('assets/virgl.cpio.gz', virgl_overlay(args.virgl / 'guest'), zipfile.ZIP_STORED)
    for name, data in runtime_libraries(args.termux_mirror).items():
        # 保留依赖库原名，让链接器直接从安装后的 APK 加载。
        apk.writestr(name, data, zipfile.ZIP_DEFLATED if name == ARM64_LIB else zipfile.ZIP_STORED)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk', type=Path, default=os.environ.get('ANDROID_HOME') or os.environ.get('ANDROID_SDK_ROOT'))
    parser.add_argument('--virgl', type=Path, help='解压后的 VirGL 组件目录，包含 host 和 guest 子目录')
    parser.add_argument('--image', type=Path, help='内置的 ARM64 桌面镜像 ZIP，首次启动自动展开')
    parser.add_argument('--vince', type=Path, help='仅构建独立的 5.2.0.22 原生测试 APK，输入 Vince ZIP')
    parser.add_argument('--test-from', nargs=2, metavar=('APK', 'SHA256'), help='复用已核对的完整 VirGL APK 运行库和镜像，编译并排测试版')
    parser.add_argument('--termux-glibc', action='store_true', help='仅供 --vince 使用，改用 Termux ARM64 glibc 做对照')
    parser.add_argument('--quick', type=Path, help='构建独立原生 Qt Quick 窗口，传入已编译的 Qt 目录')
    parser.add_argument('--test-profile', action='store_true', help='构建与日常桌面数据隔离、无仪器代码的回归包')
    parser.add_argument('--device-tests', action='store_true', help='在独立回归包中加入仪器自检和显示计时')
    parser.add_argument('--boot-test', action='store_true', help='构建独立的无窗口启动自检包，不向 Android 屏幕发送输入')
    parser.add_argument('--release', action='store_true', help='构建 Release 发布版 APK（关闭调试符号、启用 D8 --release 优化）')
    parser.add_argument('--keystore', type=Path, help='自定义签名 keystore 路径（默认复用构建目录密钥以兼容覆盖安装）')
    parser.add_argument('--ks-pass', default='pass:android', help='apksigner --ks-pass 参数')
    parser.add_argument('--ks-alias', help='签名密钥别名（可选）')
    parser.add_argument('--termux-mirror', default=TERMUX)
    parser.add_argument('--alpine-mirror', default=ALPINE)
    args = parser.parse_args()
    desktop = args.quick and (args.quick / 'desktop.zip').is_file()
    test_profile = args.test_profile or args.device_tests
    if args.release and (test_profile or args.boot_test):
        parser.error('--release cannot be combined with test flags')
    if (test_profile or args.boot_test) and not desktop:
        parser.error('native tests require a --quick desktop kit')
    if test_profile and args.boot_test:
        parser.error('--boot-test runs in a separate package')
    if args.quick and (args.vince or args.image or args.virgl or args.test_from):
        parser.error('--quick is a separate native build')
    if args.termux_glibc and not args.vince:
        parser.error('--termux-glibc requires --vince')
    if args.test_from and (args.vince or args.virgl):
        parser.error('--test-from cannot be combined with --vince or --virgl')
    if args.vince and (args.image or args.virgl):
        parser.error('--vince is independent of --image and --virgl')
    if not args.sdk:
        parser.error('set ANDROID_HOME or pass --sdk')
    if args.image:
        with zipfile.ZipFile(args.image) as image:
            entries = image.infolist()
            if (len(entries) != 4 or entries[0].filename != 'SHA256SUMS'
                    or {e.filename for e in entries[1:]} != {'Image', 'initramfs.cpio.gz', 'rootfs.ext4'}
                    or entries[0].file_size > 1024 or any(e.file_size == 0 for e in entries)
                    or image.getinfo('rootfs.ext4').file_size > 8 << 30):
                parser.error('expected a Sailfish ARM64 desktop image bundle')
    sdk = args.sdk.resolve()
    platform = sdk / 'platforms/android-36/android.jar'
    tools = sdk / 'build-tools/36.0.0'
    if not platform.is_file() or not tools.is_dir():
        parser.error('install Android SDK Platform 36 and Build Tools 36.0.0')

    def tool(name):
        return tools / (name + ('.exe' if os.name == 'nt' else ''))

    def run(*command):
        subprocess.run(command, cwd=WORK, check=True)

    (WORK / 'cache').mkdir(parents=True, exist_ok=True)
    classes = WORK / 'classes'
    if classes.exists():
        shutil.rmtree(classes)
    classes.mkdir()
    src = ROOT / ('native-probe' if args.vince or args.quick else 'src/main')
    if args.quick:
        src = src / 'quick'
    sources = sorted((src / 'java').rglob('*.java'))
    if args.quick:
        for shared in ('TouchSlots.java', 'PcmOutput.java'):
            sources.append(ROOT / 'src/main/java/org/sailfishos/vmprobe' / shared)
    if args.device_tests or args.boot_test:
        tests = ROOT / 'tests/org/sailfishos/nativequick'
        sources += [tests / 'StartupChecks.java', tests / 'NetworkChecks.java', tests / 'BootPixels.java']
        if args.boot_test:
            sources.append(tests / 'BootChecks.java')
        else:
            sources.append(tests / 'SessionChecks.java')
    javac_flags = ['-g:none'] if args.release else []
    run('javac', '-encoding', 'UTF-8', '--release', '17', *javac_flags, '-cp', platform, '-d', 'classes', *sources)
    d8_flags = ['--release'] if args.release else []
    run('java', '-cp', tools / 'lib/d8.jar', 'com.android.tools.r8.D8', *d8_flags, '--lib', platform,
        '--min-api', MIN_API, '--output', '.', *sorted(classes.rglob('*.class')))
    manifest = src / 'AndroidManifest.xml'
    resources = []
    rename = []
    if args.boot_test:
        manifest = WORK / 'AndroidManifest.xml'
        manifest.write_text('''<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="org.sailfishos.nativeboot" android:versionCode="33" android:versionName="0.9.6-test">
    <uses-permission android:name="android.permission.INTERNET"/>
    <uses-permission android:name="android.permission.ACCESS_NETWORK_STATE"/>
    <uses-permission android:name="android.permission.ACCESS_WIFI_STATE"/>
    <application android:allowBackup="false" android:extractNativeLibs="true" android:label="Sailfish Boot Test"/>
    <instrumentation android:name="org.sailfishos.nativequick.BootChecks" android:targetPackage="org.sailfishos.nativeboot"/>
</manifest>''', encoding='utf-8')
    elif desktop:
        package = 'org.sailfishos.nativechecks' if test_profile else 'org.sailfishos.nativedesktop'
        label = 'Sailfish Native Test' if test_profile else '@string/app_name'
        rename = ['--rename-manifest-package', package]
        xml = manifest.read_text(encoding='utf-8').replace('android:label="Sailfish Native Graphics"',
                                                          f'android:label="{label}" android:icon="@mipmap/ic_launcher" android:roundIcon="@mipmap/ic_launcher_round"')
        xml = xml.replace('    <application', '    <uses-permission android:name="android.permission.INTERNET"/>\n'
                          '    <uses-permission android:name="android.permission.ACCESS_NETWORK_STATE"/>\n'
                          '    <uses-permission android:name="android.permission.ACCESS_WIFI_STATE"/>\n'
                          '    <uses-permission android:name="android.permission.CHANGE_WIFI_MULTICAST_STATE"/>\n'
                          '    <uses-feature android:name="android.hardware.wifi" android:required="false"/>\n'
                          '    <uses-permission android:name="android.permission.BLUETOOTH"/>\n'
                          '    <uses-permission android:name="android.permission.BLUETOOTH_ADMIN"/>\n'
                          '    <uses-permission android:name="android.permission.BLUETOOTH_CONNECT"/>\n'
                          '    <uses-permission android:name="android.permission.BLUETOOTH_SCAN" android:usesPermissionFlags="neverForLocation"/>\n'
                          '    <uses-permission android:name="android.permission.BLUETOOTH_ADVERTISE"/>\n'
                          '    <uses-permission android:name="android.permission.ACCESS_FINE_LOCATION"/>\n'
                          '    <uses-permission android:name="android.permission.ACCESS_COARSE_LOCATION"/>\n'
                          '    <uses-feature android:name="android.hardware.bluetooth" android:required="false"/>\n'
                          '    <uses-feature android:name="android.hardware.bluetooth_le" android:required="false"/>\n'
                          '    <uses-permission android:name="android.permission.CAMERA"/>\n'
                          '    <uses-permission android:name="android.permission.RECORD_AUDIO"/>\n'
                          '    <uses-feature android:name="android.hardware.microphone" android:required="false"/>\n'
                          '    <uses-feature android:name="android.hardware.camera" android:required="false"/>\n'
                          '    <uses-feature android:name="android.hardware.camera.autofocus" android:required="false"/>\n    <application')
        xml = xml.replace('android:versionName="0.6-m2"', 'android:versionName="0.8.3"')
        xml = xml.replace('<application ', '<application android:enableOnBackInvokedCallback="true" ')
        if args.release:
            xml = xml.replace('<application ', '<application android:debuggable="false" ')
        elif not test_profile:
            xml = xml.replace('<application ', '<application android:debuggable="true" ')
        xml = xml.replace('</activity>', '<meta-data android:name="android.app.shortcuts" android:resource="@xml/shortcuts"/>'
                          '</activity><activity android:name="org.sailfishos.nativequick.DisplaySettingsActivity" '
                          f'android:taskAffinity="{package}.display" android:excludeFromRecents="true" android:exported="false"/>')
        # Static launcher shortcuts need the final package ID, including for isolated test builds.
        res = WORK / 'quick-res'
        if res.exists():
            shutil.rmtree(res)
        shutil.copytree(src / 'res', res)
        shortcuts = res / 'xml/shortcuts.xml'
        shortcuts.write_text(shortcuts.read_text(encoding='utf-8').replace('org.sailfishos.nativedesktop', package), encoding='utf-8')
        run(tool('aapt2'), 'compile', '--dir', res, '-o', 'quick-res.zip')
        resources = ['quick-res.zip']
        if args.device_tests:
            xml = xml.replace('</application>', '<activity android:name="org.sailfishos.nativequick.SessionChecks$PauseCover" '
                              'android:exported="false"/></application>')
            for name in ('SessionChecks', 'StartupChecks'):
                xml = xml.replace('</manifest>', f'<instrumentation android:name="org.sailfishos.nativequick.{name}" '
                                  f'android:targetPackage="{package}"/></manifest>')
        manifest = WORK / 'AndroidManifest.xml'
        manifest.write_text(xml, encoding='utf-8')
    if args.test_from:
        base = Path(args.test_from[0]).resolve()
        run('java', '-jar', tools / 'lib/apksigner.jar', 'verify', base)
        # The bundled disk is only imported on first use. Keep the expanded image separate from smoke tests.
        label, package = ('Sailfish VM Apps', 'vmapps') if args.image else ('Sailfish VM Test', 'vmtest')
        rename = ['--rename-manifest-package', 'org.sailfishos.' + package]
        xml = manifest.read_text(encoding='utf-8').replace('android:label="Sailfish VM"', f'android:label="{label}"')
        manifest = WORK / 'AndroidManifest.xml'
        manifest.write_text(xml, encoding='utf-8')
    run(tool('aapt2'), 'link', '-I', platform, '--manifest', manifest,
        *rename, *resources,
        '--min-sdk-version', MIN_API, '--target-sdk-version', '28', '-o', 'probe-unsigned.apk')
    with zipfile.ZipFile(WORK / 'probe-unsigned.apk', 'a') as apk:
        apk.write(WORK / 'classes.dex', 'classes.dex', zipfile.ZIP_DEFLATED)
        if args.vince or args.quick:
            from native_payload import add_native
            runtime = None
            if args.termux_glibc or args.quick:
                runtime = fetch(WORK / 'cache', 'https://packages.termux.dev/apt/termux-glibc/',
                                'pool/stable/g/glibc/glibc_2.44_aarch64.deb',
                                '5392d254e84c436e96783bcb6ffffe429d6b24c7ad00490f23f06f66c4769fb6')
            add_native(apk, args.vince, src, verify_elf, deb_payload(runtime) if runtime else None, args.quick)
            if desktop and (args.quick / 'lib/libangle-wayland.so').is_file() and (args.quick / 'tools/gpucheck').is_file():
                binary = (args.quick / 'tools/gpucheck').read_bytes()
                verify_elf(binary, 'gpucheck')
                apk.writestr('lib/arm64-v8a/libsf_gpucheck.so', binary, zipfile.ZIP_DEFLATED)
            if desktop and (args.quick / 'host/libsfosdisplay.so').is_file():
                binary = (args.quick / 'host/libsfosdisplay.so').read_bytes()
                verify_elf(binary, 'libsfosdisplay.so')
                apk.writestr('lib/arm64-v8a/libsfosdisplay.so', binary, zipfile.ZIP_DEFLATED)
            if args.device_tests or args.boot_test:
                checks = ('networkcheck', 'alarmcheck') if args.boot_test else ('networkcheck', 'cameracheck', 'gallerycheck', 'contactscheck', 'audiocheck')
                for check in checks:
                    binary = (args.quick / 'tools' / check).read_bytes()
                    verify_elf(binary, check)
                    apk.writestr('lib/arm64-v8a/libsf_' + check + '.so', binary, zipfile.ZIP_DEFLATED)
        elif args.test_from:
            reuse_vm(apk, base, args.test_from[1], args.image)
        else:
            add_vm(apk, args)
    run(tool('zipalign'), '-f', '16384', 'probe-unsigned.apk', 'probe-aligned.apk')
    if args.keystore:
        ks_path = args.keystore.resolve()
        if not ks_path.is_file():
            parser.error(f'keystore not found: {ks_path}')
        ks_pass = args.ks_pass
    else:
        ks_path = WORK / 'debug.jks'
        ks_pass = 'pass:android'
        if not ks_path.exists():
            run('keytool', '-genkeypair', '-keystore', 'debug.jks', '-storepass', 'android',
                '-alias', 'androiddebugkey', '-keypass', 'android', '-keyalg', 'RSA', '-keysize', '2048',
                '-validity', '3650', '-dname', 'CN=Android Debug')
    signing = ('java', '-jar', tools / 'lib/apksigner.jar')
    alias_args = ('--ks-key-alias', args.ks_alias) if args.ks_alias else ()
    run(*signing, 'sign', '--ks', ks_path, '--ks-pass', ks_pass, *alias_args,
        '--min-sdk-version', MIN_API, '--v1-signing-enabled', 'false', '--alignment-preserved', 'true',
        '--out', 'probe-signed.apk', 'probe-aligned.apk')
    run(*signing, 'verify', 'probe-signed.apk')
    run(tool('zipalign'), '-c', '16384', 'probe-signed.apk')
    version_match = re.search(r'android:versionName="([^"]+)"', manifest.read_text(encoding='utf-8'))
    version = version_match.group(1) if version_match else '0.0.0'
    output = 'sailfish-arm64.apk' if args.image else 'sailfish-arm64-probe.apk'
    if args.boot_test:
        output = 'sailfish-native-boot-test.apk'
    elif args.device_tests:
        output = 'sailfish-native-checks.apk'
    elif args.test_profile:
        output = 'sailfish-native-profile.apk'
    elif args.quick:
        if desktop:
            suffix = 'release' if args.release else 'debug'
            output = f'凤尾鱼_{version}_{suffix}.apk'
        else:
            output = 'sailfish-native-quick.apk'
    elif args.vince:
        output = 'sailfish-native-glibc.apk' if args.termux_glibc else 'sailfish-native-test.apk'
    elif args.test_from:
        output = 'sailfish-vm-apps.apk' if args.image else 'sailfish-vm-test.apk'
    final_apk = (WORK / 'probe-signed.apk').replace(WORK / output)
    if hasattr(sys.stdout, 'reconfigure'):
        sys.stdout.reconfigure(errors='replace')
    print(final_apk)


if __name__ == '__main__':
    main()
