#!/usr/bin/env python3
"""将本地 ARM64 引导文件与 ext4 磁盘打包给安卓应用。"""
import argparse
import hashlib
from pathlib import Path
from zipfile import ZipFile, ZIP_DEFLATED

FILES = ('Image', 'initramfs.cpio.gz', 'rootfs.ext4')


def sha256(path):
    digest = hashlib.sha256()
    with path.open('rb') as source:
        for data in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(data)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    for name in FILES:
        if not (args.directory / name).is_file():
            parser.error(f'缺少 {name}')
    manifest = ''.join(f'{sha256(args.directory / name)}  {name}\n' for name in FILES)
    with ZipFile(args.output, 'x', compression=ZIP_DEFLATED, compresslevel=1) as archive:
        archive.writestr('SHA256SUMS', manifest)
        for name in FILES:
            archive.write(args.directory / name, name)
    print(args.output)


if __name__ == '__main__':
    main()
