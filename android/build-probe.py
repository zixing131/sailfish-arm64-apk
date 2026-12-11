#!/usr/bin/env python3
"""使用 Android SDK 和 JDK 构建仅供本地测试的 ARM64 启动探针 APK。"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import gzip
import hashlib
import io
import os
from pathlib import Path
import stat
import struct
import subprocess
import tarfile
from urllib.parse import quote
from urllib.request import urlopen
import zipfile

ROOT = Path(__file__).resolve().parent
WORK = ROOT / '.probe-build'
ARM64_LIB = 'lib/arm64-v8a/libqemu_probe.so'
ALPINE = 'https://dl-cdn.alpinelinux.org/alpine/'
TERMUX = 'https://packages.termux.dev/apt/termux-main/'
LINUX = ('v3.23/main/aarch64/linux-virt-6.18.67-r0.apk',
         '0cb991ccc49ce548ac103f579679dd2ca3456fcfed511152fd6f7f2274a48bbd')
MODULE_DIR = 'lib/modules/6.18.67-0-virt/'
BUSYBOX = ('v3.23/main/aarch64/busybox-static-1.37.0-r31.apk',
           'b947f70c16c0d8da399b353920749289aa4ecaa565aa40c87109d053d9320188')
MIN_API = '30'


def fetch(base, path, digest):
    cached = WORK / 'cache' / digest
    if cached.exists():
        data = cached.read_bytes()
    else:
        url = base.rstrip('/') + '/' + quote(path)
        with urlopen(url, timeout=120) as response:
            data = response.read()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f'SHA-256 mismatch: {path} ({cached})')
    if not cached.exists():
        cached.write_bytes(data)
    return data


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
        with deb_payload(fetch(mirror, path, digest)) as tar:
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


def initramfs(busybox, modules):
    def entry(ino, name, mode, data, rdev=(0, 0)):
        name = name.encode('ascii') + b'\0'
        fields = (ino, mode, 0, 0, 1, 0, len(data), 0, 0, *rdev, len(name), 0)
        header = b'070701' + ''.join(f'{value:08x}' for value in fields).encode() + name
        return header + bytes(-len(header) % 4) + data + bytes(-len(data) % 4)

    dirs = [entry(i, name, stat.S_IFDIR | 0o755, b'')
            for i, name in enumerate(('bin', 'dev', 'sys', 'modules'), 1)]
    files = [entry(5, 'dev/console', stat.S_IFCHR | 0o600, b'', (5, 1)),
             entry(6, 'bin/busybox', stat.S_IFREG | 0o755, busybox),
             entry(7, 'init', stat.S_IFREG | 0o755, (ROOT / 'probe-init.sh').read_text(encoding='utf-8').encode())]
    files += [entry(i + 8, f'modules/{i:02d}-{Path(name).name}', stat.S_IFREG | 0o644, data)
              for i, (name, data) in enumerate(modules.items())]
    return gzip.compress(b''.join(dirs + files + [entry(0, 'TRAILER!!!', 0, b'')]), mtime=0)


def guest_files(mirror):
    with tarfile.open(fileobj=io.BytesIO(fetch(mirror, *LINUX)), mode='r:gz', ignore_zeros=True) as archive:
        zboot = archive.extractfile('boot/vmlinuz-virt').read()
        dependencies = {name: deps.split() for line in archive.extractfile(MODULE_DIR + 'modules.dep')
                        if line.strip() for name, deps in [line.decode().split(':', 1)]}
        modules = {}

        def add_module(name):
            if name not in modules:
                for dep in dependencies[name]:
                    add_module(dep)
                modules[name] = archive.extractfile(MODULE_DIR + name).read()

        for filename in ('evdev.ko.gz', 'virtio_input.ko.gz', 'virtio-gpu.ko.gz'):
            add_module(next(name for name in dependencies if name.endswith('/' + filename)))
    if zboot[4:8] != b'zimg':
        raise ValueError('expected an Alpine EFI zboot kernel')
    start, size = struct.unpack_from('<II', zboot, 8)
    kernel = gzip.decompress(zboot[start:start + size])
    if kernel[56:60] != b'ARM\x64':
        raise ValueError('not an ARM64 Linux Image')
    with tarfile.open(fileobj=io.BytesIO(fetch(mirror, *BUSYBOX)), mode='r:gz', ignore_zeros=True) as archive:
        busybox = archive.extractfile('bin/busybox.static').read()
    return {'assets/Image': kernel, 'assets/probe.cpio.gz': initramfs(busybox, modules)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk', type=Path, default=os.environ.get('ANDROID_HOME') or os.environ.get('ANDROID_SDK_ROOT'))
    parser.add_argument('--termux-mirror', default=TERMUX)
    parser.add_argument('--alpine-mirror', default=ALPINE)
    args = parser.parse_args()
    if not args.sdk:
        parser.error('set ANDROID_HOME or pass --sdk')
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
    (WORK / 'classes').mkdir(exist_ok=True)
    src = ROOT / 'src/main'
    run('javac', '-encoding', 'UTF-8', '--release', '17', '-cp', platform, '-d', 'classes',
        src / 'java/org/sailfishos/vmprobe/ProbeActivity.java')
    run('java', '-cp', tools / 'lib/d8.jar', 'com.android.tools.r8.D8', '--lib', platform,
        '--min-api', MIN_API, '--output', '.', 'classes/org/sailfishos/vmprobe/ProbeActivity.class')
    run(tool('aapt2'), 'link', '-I', platform, '--manifest', src / 'AndroidManifest.xml',
        '--min-sdk-version', MIN_API, '--target-sdk-version', '36', '-o', 'probe-unsigned.apk')
    with zipfile.ZipFile(WORK / 'probe-unsigned.apk', 'a') as apk:
        apk.write(WORK / 'classes.dex', 'classes.dex', zipfile.ZIP_DEFLATED)
        for name, data in guest_files(args.alpine_mirror).items():
            apk.writestr(name, data, zipfile.ZIP_DEFLATED)
        for name, data in runtime_libraries(args.termux_mirror).items():
            # 保留依赖库原名，让链接器直接从安装后的 APK 加载。
            apk.writestr(name, data, zipfile.ZIP_DEFLATED if name == ARM64_LIB else zipfile.ZIP_STORED)
    run(tool('zipalign'), '-f', '16384', 'probe-unsigned.apk', 'probe-aligned.apk')
    if not (WORK / 'debug.jks').exists():
        run('keytool', '-genkeypair', '-keystore', 'debug.jks', '-storepass', 'android',
            '-alias', 'androiddebugkey', '-keypass', 'android', '-keyalg', 'RSA', '-keysize', '2048',
            '-validity', '3650', '-dname', 'CN=Android Debug')
    signing = ('java', '-jar', tools / 'lib/apksigner.jar')
    run(*signing, 'sign', '--ks', 'debug.jks', '--ks-pass', 'pass:android',
        '--min-sdk-version', MIN_API, '--v1-signing-enabled', 'false', '--alignment-preserved', 'true',
        '--out', 'probe-signed.apk', 'probe-aligned.apk')
    run(*signing, 'verify', 'probe-signed.apk')
    run(tool('zipalign'), '-c', '16384', 'probe-signed.apk')
    print((WORK / 'probe-signed.apk').replace(WORK / 'sailfish-arm64-probe.apk'))


if __name__ == '__main__':
    main()
