#!/usr/bin/env python3
"""Provision an isolated copy of a Sailfish 5.2 desktop using the guest's own package manager."""
import argparse
import gzip
from pathlib import Path
import shutil
import stat
import subprocess
import tempfile

from virt_fixture import entry


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('desktop', type=Path, help='clean extracted project image, not a live disk')
    parser.add_argument('overlay', type=Path, help='matching phone-overlay.cpio.gz with virtio_net')
    parser.add_argument('output', type=Path, help='new output directory')
    args = parser.parse_args()
    src, out = args.desktop.resolve(), args.output.resolve()
    args.output.mkdir()
    for name in ('Image', 'initramfs.cpio.gz'):
        shutil.copyfile(src / name, out / name)
    partial = out / 'rootfs.ext4.partial'
    shutil.copyfile(src / 'rootfs.ext4', partial)
    init = Path(__file__).with_name('expand-desktop.sh').read_text(encoding='utf-8').encode()
    archive = entry(1, 'expand', stat.S_IFREG | 0o755, init) + entry(0, 'TRAILER!!!', 0, b'')
    with tempfile.TemporaryDirectory() as temp:
        ramdisk = Path(temp) / 'expand.cpio.gz'
        ramdisk.write_bytes((out / 'initramfs.cpio.gz').read_bytes() + args.overlay.read_bytes()
                            + gzip.compress(archive, mtime=0))
        command = ['qemu-system-aarch64', '-machine', 'virt,gic-version=2', '-cpu', 'max,sve=off,sme=off',
                   '-accel', 'tcg,thread=multi', '-smp', '4', '-m', '3072', '-nodefaults', '-display', 'none',
                   '-serial', 'stdio', '-no-reboot', '-kernel', 'Image', '-initrd', str(ramdisk),
                   '-drive', 'file=rootfs.ext4.partial,format=raw,if=none,id=os', '-device', 'virtio-blk-pci,drive=os',
                   '-netdev', 'user,id=net,ipv6=off', '-device', 'virtio-net-pci,netdev=net,romfile=',
                   '-append', 'console=ttyAMA0 rdinit=/expand net.ifnames=0 panic=1']
        with (out / 'provision.log').open('wb') as log:
            subprocess.run(command, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                           cwd=out, check=True, timeout=2400)
    lines = (out / 'provision.log').read_text(errors='replace').splitlines()
    if 'SAILFISH_APPLICATIONS_INSTALLED' not in lines or not any('reboot: Power down' in line for line in lines):
        raise RuntimeError(f'package installation or shutdown failed; inspect {out / "provision.log"}')
    partial.rename(out / 'rootfs.ext4')
    print(out / 'rootfs.ext4')


if __name__ == '__main__':
    main()
