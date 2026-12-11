#!/bin/busybox sh
export PATH=/bin
printf '\nSAILFISH_PROBE_ARCH=%s\n' "$(busybox uname -m)"
set -e
busybox mount -t devtmpfs devtmpfs /dev
busybox mount -t sysfs sysfs /sys
for module in /modules/*.ko.gz; do
    busybox gzip -dc "$module" > /module.ko
    busybox insmod /module.ko
done
busybox rm /module.ko

# 等虚拟显卡和平板设备就绪后，再切换到 tty1。
for second in 1 2 3 4 5; do
    if [ -c /dev/fb0 ] && [ -c /dev/input/event0 ]; then break; fi
    busybox sleep 1
done
[ -c /dev/fb0 ] && [ -c /dev/input/event0 ] || { echo 'Missing virtual GPU or tablet'; exit 1; }
busybox chvt 1
printf '\033[?25l\033[97;44m\033[2J\033[H\n  ARM64 Linux display probe\n\n  Drag across this screen to test the virtual tablet.\n' > /dev/tty1
echo 'SAILFISH_PROBE_DISPLAY=ready'

# AArch64 的 input_event 在 16 字节时间戳后依次存放类型、编号和值。
pressed=0
moved=0
exec 3</dev/input/event0
while busybox dd bs=24 count=1 <&3 2>/dev/null > /event && [ -s /event ]; do
    set -- $(busybox od -An -tu2 -j16 -N8 /event)
    if [ "$1:$2:$3" = '1:272:1' ]; then
        pressed=1
        moved=0
    elif [ "$1" = 3 ] && [ "$pressed" = 1 ]; then
        moved=1
    elif [ "$1:$2:$3" = '1:272:0' ]; then
        if [ "$pressed:$moved" = 1:1 ]; then break; fi
        pressed=0
    fi
done
[ "$pressed:$moved" = 1:1 ] || { echo 'Guest did not receive a drag'; exit 1; }
printf '\033[97;42m\033[2J\033[H\n  ARM64 guest received the drag.\n' > /dev/tty1
echo 'SAILFISH_PROBE_DRAG=received'
busybox sleep 2
busybox poweroff -f
exec busybox sleep 120
