#!/usr/bin/env python3
"""验证 QEMU 上的 Lipstick 进程、Wayland 套接字和虚拟屏幕。"""
import argparse
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time

from virt_fixture import update_phone_init


def snapshot(path, screenshot):
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        connection.connect(str(path))
        with connection.makefile('rwb') as stream:
            if 'QMP' not in json.loads(stream.readline()):
                raise ValueError('没有收到 QMP 问候')
            for args in ({'execute': 'qmp_capabilities'},
                         {'execute': 'screendump', 'arguments': {'filename': str(screenshot)}}):
                stream.write(json.dumps(args).encode() + b'\n')
                stream.flush()
                while True:
                    response = json.loads(stream.readline())
                    if 'error' in response:
                        raise ValueError(response['error'])
                    if 'return' in response:
                        break


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--phone-overlay', type=Path, help='附加 APK 的 phone-overlay.cpio.gz，验证旧磁盘的手机竖屏配置')
    parser.add_argument('--first-boot', action='store_true', help='验证首次设置向导，不能代替桌面就绪检查')
    args = parser.parse_args()
    if args.first_boot and not args.phone_overlay:
        parser.error('--first-boot requires --phone-overlay')
    marker = 'SAILFISH_SETUP_STARTED' if args.first_boot else 'SAILFISH_DESKTOP_READY'
    output = args.directory.resolve()
    with tempfile.TemporaryDirectory(prefix='sfos-qmp-') as temp, (output / 'serial.log').open('wb') as log:
        monitor = Path(temp) / 'monitor'
        initrd = output / 'initramfs.cpio.gz'
        init = '/init'
        if args.phone_overlay:
            base = initrd.read_bytes()
            initrd = Path(temp) / 'phone.cpio.gz'
            initrd.write_bytes(base + update_phone_init(args.phone_overlay.read_bytes()))
            init = '/sfos-phone-init'
        command = ['qemu-system-aarch64', '-machine', 'virt,gic-version=2', '-cpu', 'max,sve=off,sme=off', '-accel', 'tcg',
                   '-smp', '4', '-m', '3072', '-nodefaults', '-display', 'none', '-qmp', f'unix:{monitor},server=on,wait=off',
                   '-serial', 'stdio', '-nic', 'none', '-no-reboot', '-device', 'virtio-gpu-pci,xres=540,yres=960',
                   '-device', 'virtio-multitouch-pci', '-kernel', 'Image', '-initrd', str(initrd), '-snapshot',
                   '-drive', 'file=rootfs.ext4,format=raw,if=none,id=rootdisk', '-device', 'virtio-blk-pci,drive=rootdisk',
                   '-append', f'console=ttyAMA0 rdinit={init} systemd.unified_cgroup_hierarchy=1']
        with subprocess.Popen(command, cwd=output, stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT) as vm:
            try:
                deadline = time.monotonic() + 300
                while vm.poll() is None and time.monotonic() < deadline:
                    serial = (output / 'serial.log').read_text(errors='replace')
                    if marker in serial and (not args.phone_overlay or 'SAILFISH_PHONE_CONFIG=active' in serial):
                        break
                    time.sleep(2)
                else:
                    raise ValueError(f'未收到 {marker} 或手机配置未生效，查看 serial.log')
                screenshot = output / 'desktop.ppm'
                for _ in range(25):
                    snapshot(monitor, screenshot)
                    image = screenshot.read_bytes()
                    # 少量非黑像素可能只是虚拟终端光标，不能当作桌面。
                    if image.startswith(b'P6\n540 960\n'):
                        pixels = image.split(b'\n', 3)[3]
                        if len(set(pixels)) >= 16 and pixels.count(0) < len(pixels) * 0.95:
                            break
                    time.sleep(2)
                else:
                    raise ValueError('虚拟显卡没有绘制足够的画面内容')
                vm.stdin.write(b'SAILFISH_VM_POWEROFF\n')
                vm.stdin.flush()
                if vm.wait(timeout=45) or 'reboot: Power down' not in (output / 'serial.log').read_text(errors='replace'):
                    raise ValueError('没有观测到客户机正常关机')
            finally:
                if vm.poll() is None:
                    vm.kill()
    print(f'通过：{marker}，虚拟显示输出有画面，客户机正常关机。')


if __name__ == '__main__':
    main()
