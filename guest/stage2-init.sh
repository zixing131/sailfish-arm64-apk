#!/bin/busybox sh
set -eu
b=/bin/busybox
$b mount -t devtmpfs devtmpfs /dev
for module in /modules/*.ko.gz; do
    $b gzip -dc "$module" > /module.ko
    $b insmod /module.ko
done

# 等待 virtio 磁盘完成探测；不将探针的 BusyBox 当作系统的 PID 1。
for second in 1 2 3 4 5 6 7 8 9 10; do
    [ ! -b /dev/vda ] || break
    $b sleep 1
done
[ -b /dev/vda ] || { echo 'SAILFISH_STAGE2_ERROR: /dev/vda not found'; exit 1; }
$b mount -t ext4 /dev/vda /newroot
[ -x /newroot/usr/lib/systemd/systemd ] || { echo 'SAILFISH_STAGE2_ERROR: systemd not found'; exit 1; }
echo 'SAILFISH_STAGE2_ROOT_MOUNTED'
$b mount -o move /dev /newroot/dev
exec $b switch_root -c /dev/console /newroot /usr/lib/systemd/systemd
