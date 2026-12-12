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

# 等虚拟显卡和触摸屏设备就绪后，再切换到 tty1。
for second in 1 2 3 4 5; do
    if [ -c /dev/fb0 ] && [ -c /dev/input/event0 ]; then break; fi
    busybox sleep 1
done
[ -c /dev/fb0 ] && [ -c /dev/input/event0 ] || { echo 'Missing virtual GPU or touchscreen'; exit 1; }
[ "$(busybox cat /sys/class/input/event0/device/name)" = 'QEMU Virtio MultiTouch' ]
echo 'SAILFISH_PROBE_INPUT=touchscreen'
busybox chvt 1
printf '\033[?25l\033[97;44m\033[2J\033[H\n  ARM64 Linux display probe\n\n  Drag across this screen to test the touchscreen.\n' > /dev/tty1
echo 'SAILFISH_PROBE_DISPLAY=ready'

# AArch64 的 input_event 在 16 字节时间戳后依次存放类型、编号和值。
slot=0
first=0
second=0
x0= y0= x1=
moved0=0 moved1=0 continued=0
exec 3</dev/input/event0
while busybox dd bs=24 count=1 <&3 2>/dev/null > /event && [ -s /event ]; do
    set -- $(busybox od -An -tu2 -j16 -N8 /event)
    case "$1:$2:$slot:$3" in
        3:47:*) slot=$3 ;;
        3:57:0:65535) first=0 ;;
        3:57:1:65535) second=0; break ;;
        3:57:0:*) first=1 ;;
        3:57:1:*) second=1 ;;
        3:53:0:*)
            if [ -n "$x0" ] && [ "$x0" != "$3" ] && [ "$first:$second" = 1:1 ]; then moved0=1; fi
            x0=$3 ;;
        3:54:0:*)
            if [ -n "$y0" ] && [ "$y0" != "$3" ] && [ "$first:$second" = 1:1 ]; then moved0=1; fi
            y0=$3 ;;
        3:53:1:*)
            if [ -n "$x1" ] && [ "$x1" != "$3" ] && [ "$second" = 1 ]; then
                if [ "$first" = 1 ]; then moved1=1; else continued=1; fi
            fi
            x1=$3 ;;
    esac
done
[ "$moved0:$moved1:$continued:$first:$second" = 1:1:1:0:0 ] || { echo 'Guest did not receive two independent contacts'; exit 1; }
echo 'SAILFISH_PROBE_MULTITOUCH=passed'
printf '\033[97;42m\033[2J\033[H\n  ARM64 guest received the drag.\n' > /dev/tty1
echo 'SAILFISH_PROBE_DRAG=received'
busybox sleep 2
busybox poweroff -f
exec busybox sleep 120
