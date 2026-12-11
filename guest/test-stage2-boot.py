#!/usr/bin/env python3
"""用串口确认 Sailfish 从 ext4 启动到 systemd 并正常关机。"""
import argparse
import json
from pathlib import Path
import subprocess


def verify_boot(exit_code, log, release):
    mounted = log.find('SAILFISH_STAGE2_ROOT_MOUNTED')
    ready = log.find(f'SAILFISH_STAGE2_READY version={release} arch=aarch64 root=ext4 cgroup=v2')
    poweroff = log.find('reboot: Power down', max(ready, 0))
    if not (exit_code == 0 and 0 <= mounted < ready < poweroff):
        raise ValueError(f'未确认 Sailfish systemd 启动及正常关机（QEMU 退出码：{exit_code}）')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path, help='包含 Image、initramfs.cpio.gz 和 rootfs.ext4 的目录')
    args = parser.parse_args()
    release = json.loads((Path(__file__).resolve().parents[1] / 'config/release.json').read_text())['version']
    for name in ('Image', 'initramfs.cpio.gz', 'rootfs.ext4'):
        if not (args.directory / name).is_file():
            parser.error(f'缺少 {name}')
    command = ['qemu-system-aarch64', '-machine', 'virt,gic-version=2', '-cpu', 'max',
               '-accel', 'tcg', '-smp', '2', '-m', '1024', '-nodefaults', '-display', 'none',
               '-monitor', 'none', '-serial', 'stdio', '-nic', 'none', '-no-reboot',
               '-kernel', 'Image', '-initrd', 'initramfs.cpio.gz', '-snapshot',
               '-drive', 'file=rootfs.ext4,format=raw,if=none,id=rootdisk',
               '-device', 'virtio-blk-pci,drive=rootdisk',
               '-append', 'console=ttyAMA0 rdinit=/init systemd.unified_cgroup_hierarchy=1 '
                          'systemd.unit=sailfish-stage2.service']
    log = args.directory / 'serial.log'
    with log.open('wb') as output:
        try:
            vm = subprocess.run(command, cwd=args.directory, stdout=output, stderr=subprocess.STDOUT,
                                stdin=subprocess.DEVNULL, timeout=180)
        except subprocess.TimeoutExpired:
            parser.exit(1, f'等待 Sailfish 启动或关机超时，日志：{log}\n')
    try:
        verify_boot(vm.returncode, log.read_text(encoding='utf-8', errors='replace'), release)
    except ValueError as error:
        parser.exit(1, f'{error}，日志：{log}\n')
    print(f'通过：Sailfish {release} ARM64 已启动并正常关机，日志：{log}')


if __name__ == '__main__':
    main()
