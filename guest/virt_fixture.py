"""为 QEMU virt 构建 ARM64 内核与最小初始文件系统。"""
import argparse
import gzip
import hashlib
import io
from pathlib import Path
import stat
import struct
import tarfile
from urllib.parse import quote
from urllib.request import urlopen

ALPINE = 'https://dl-cdn.alpinelinux.org/alpine/'
LINUX = ('v3.23/main/aarch64/linux-virt-6.18.67-r0.apk',
         '0cb991ccc49ce548ac103f579679dd2ca3456fcfed511152fd6f7f2274a48bbd')
MODULE_DIR = 'lib/modules/6.18.67-0-virt/'
BUSYBOX = ('v3.23/main/aarch64/busybox-static-1.37.0-r31.apk',
           'b947f70c16c0d8da399b353920749289aa4ecaa565aa40c87109d053d9320188')


def fetch(cache, base, path, digest):
    cached = cache / digest
    if cached.exists():
        data = cached.read_bytes()
    else:
        with urlopen(base.rstrip('/') + '/' + quote(path), timeout=120) as response:
            data = response.read()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f'SHA-256 mismatch: {path} ({cached})')
    if not cached.exists():
        cached.write_bytes(data)
    return data


def entry(ino, name, mode, data, rdev=(0, 0)):
    name = name.encode('ascii') + b'\0'
    fields = (ino, mode, 0, 0, 1, 0, len(data), 0, 0, *rdev, len(name), 0)
    header = b'070701' + ''.join(f'{value:08x}' for value in fields).encode() + name
    return header + bytes(-len(header) % 4) + data + bytes(-len(data) % 4)


def virgl_overlay(directory):
    files = ['libEGL.so.1', 'libGLESv2.so.2', 'libgbm.so.1', 'libglapi.so.0', 'virtio_gpu_dri.so', 'probe']
    init = Path(__file__).with_name('virgl-init.sh').read_text(encoding='utf-8').encode()
    entries = [entry(1, 'virgl', stat.S_IFDIR | 0o755, b''),
               entry(2, 'virgl/init.sh', stat.S_IFREG | 0o644, init)]
    for ino, name in enumerate(files, 3):
        data = (directory / name).read_bytes()
        if data[:6] != b'\x7fELF\x02\x01' or data[18:20] != b'\xb7\x00':
            raise ValueError(f'not an ARM64 guest ELF: {name}')
        entries.append(entry(ino, 'virgl/' + name, stat.S_IFREG | 0o755, data))
    return gzip.compress(b''.join(entries + [entry(0, 'TRAILER!!!', 0, b'')]), mtime=0)


def update_phone_init(overlay):
    # Linux accepts concatenated initramfs archives. Retain the kernel-matched modules from the APK.
    init = Path(__file__).with_name('stage2-init.sh').read_text(encoding='utf-8').encode()
    patch = entry(1, 'sfos-phone-init', stat.S_IFREG | 0o755, init) + entry(0, 'TRAILER!!!', 0, b'')
    return overlay + gzip.compress(patch, mtime=0)


def phone_overlay(cache, mirror):
    directory = Path(__file__).parent
    init = (directory / 'stage2-init.sh').read_text(encoding='utf-8').encode()
    mode = (directory / 'mobile-kms.json').read_bytes()
    with tarfile.open(fileobj=io.BytesIO(fetch(cache, mirror, *LINUX)), mode='r:gz', ignore_zeros=True) as archive:
        modules = kernel_modules(archive, ('virtio_net.ko.gz', 'virtio_snd.ko.gz'))
    return gzip.compress(b''.join((
        entry(1, 'sfos-phone-init', stat.S_IFREG | 0o755, init),
        entry(2, 'sfos-phone-kms.json', stat.S_IFREG | 0o644, mode),
        *(entry(i + 3, f'modules/phone-{i:02d}-{Path(name).name}', stat.S_IFREG | 0o644, data)
          for i, (name, data) in enumerate(modules.items())),
        entry(0, 'TRAILER!!!', 0, b''),
    )), mtime=0)


def initramfs(busybox, modules, init_script, mount_dir):
    dirs = [entry(i, name, stat.S_IFDIR | 0o755, b'')
            for i, name in enumerate(('bin', 'dev', 'modules', mount_dir), 1)]
    files = [entry(5, 'dev/console', stat.S_IFCHR | 0o600, b'', (5, 1)),
             entry(6, 'bin/busybox', stat.S_IFREG | 0o755, busybox),
             entry(7, 'init', stat.S_IFREG | 0o755, init_script)]
    files += [entry(i + 8, f'modules/{i:02d}-{Path(name).name}', stat.S_IFREG | 0o644, data)
              for i, (name, data) in enumerate(modules.items())]
    return gzip.compress(b''.join(dirs + files + [entry(0, 'TRAILER!!!', 0, b'')]), mtime=0)


def kernel_modules(archive, drivers):
    dependencies = {name: deps.split() for line in archive.extractfile(MODULE_DIR + 'modules.dep')
                    if line.strip() for name, deps in [line.decode().split(':', 1)]}
    modules = {}

    def add_module(name):
        if name not in modules:
            for dep in dependencies[name]:
                add_module(dep)
            modules[name] = archive.extractfile(MODULE_DIR + name).read()

    for filename in drivers:
        add_module(next(name for name in dependencies if name.endswith('/' + filename)))
    return modules


def guest_files(cache, mirror, init, drivers, mount_dir):
    with tarfile.open(fileobj=io.BytesIO(fetch(cache, mirror, *LINUX)), mode='r:gz', ignore_zeros=True) as archive:
        zboot = archive.extractfile('boot/vmlinuz-virt').read()
        modules = kernel_modules(archive, drivers)
    if zboot[4:8] != b'zimg':
        raise ValueError('expected an Alpine EFI zboot kernel')
    start, size = struct.unpack_from('<II', zboot, 8)
    kernel = gzip.decompress(zboot[start:start + size])
    if kernel[56:60] != b'ARM\x64':
        raise ValueError('not an ARM64 Linux Image')
    with tarfile.open(fileobj=io.BytesIO(fetch(cache, mirror, *BUSYBOX)), mode='r:gz', ignore_zeros=True) as archive:
        busybox = archive.extractfile('bin/busybox.static').read()
    return kernel, initramfs(busybox, modules, init.read_text(encoding='utf-8').encode(), mount_dir)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--cache', type=Path)
    parser.add_argument('--desktop', action='store_true', help='加入 virtio 显卡和触控驱动')
    parser.add_argument('--alpine-mirror', default=ALPINE)
    args = parser.parse_args()
    cache = args.cache or args.output / 'cache'
    cache.mkdir(parents=True, exist_ok=True)
    drivers = ('virtio_blk.ko.gz', 'ext4.ko.gz')
    if args.desktop:
        drivers += ('evdev.ko.gz', 'virtio_input.ko.gz', 'virtio-gpu.ko.gz')
    kernel, initrd = guest_files(cache, args.alpine_mirror, Path(__file__).with_name('stage2-init.sh'),
                                 drivers, 'newroot')
    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / 'Image').write_bytes(kernel)
    (args.output / 'initramfs.cpio.gz').write_bytes(initrd)


if __name__ == '__main__':
    main()
