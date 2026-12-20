#!/bin/busybox sh
set -eu
b=/bin/busybox
$b mount -t devtmpfs devtmpfs /dev
for module in /modules/*.ko.gz; do
    $b gzip -dc "$module" > /module.ko
    case "$module" in
        /modules/phone-*) $b insmod /module.ko || echo "SAILFISH_OPTIONAL_MODULE_FAILED=$module" ;;
        *) $b insmod /module.ko ;;
    esac
done

# 等待 virtio 磁盘完成探测；不将探针的 BusyBox 当作系统的 PID 1。
for second in 1 2 3 4 5 6 7 8 9 10; do
    [ ! -b /dev/vda ] || break
    $b sleep 1
done
[ -b /dev/vda ] || { echo 'SAILFISH_STAGE2_ERROR: /dev/vda not found'; exit 1; }
$b mount -t ext4 /dev/vda /newroot
[ -x /newroot/usr/lib/systemd/systemd ] || { echo 'SAILFISH_STAGE2_ERROR: systemd not found'; exit 1; }
if [ -f /sfos-phone-kms.json ]; then
    # 只覆盖本次启动的配置，让已导入的磁盘切换为竖屏且保留用户数据。
    kms=/newroot/etc/qt5/eglfs-kms.json
    compositor=/newroot/var/lib/environment/compositor/99-virt.conf
    if [ ! -f "$kms" ] || [ ! -f "$compositor" ]; then
        echo 'SAILFISH_PHONE_ERROR: expected a Sailfish desktop image'
        exit 1
    fi
    $b mount -t tmpfs -o mode=0755,nodev,nosuid tmpfs /newroot/run
    $b cp /sfos-phone-kms.json /newroot/run/sfos-phone-kms.json
    $b sed -e '/^QT_QPA_EVDEV_MOUSE_PARAMETERS=/d' -e '/^QT_QPA_EGLFS_HIDECURSOR=/d' \
        -e 's/^LP_NUM_THREADS=2$/LP_NUM_THREADS=4/' \
        "$compositor" > /newroot/run/sfos-phone-compositor.conf
    printf 'QT_QPA_EGLFS_HIDECURSOR=1\n' >> /newroot/run/sfos-phone-compositor.conf
    if [ -f /virgl/init.sh ]; then . /virgl/init.sh; fi
    $b mount -o bind /newroot/run/sfos-phone-kms.json "$kms"
    $b mount -o bind /newroot/run/sfos-phone-compositor.conf "$compositor"
    # libslirp 的宿主 DNS 路径指向 Termux，独立 APK 使用 Android 当前网络的 IPv4 DNS。
    if [ -n "${sfosdns:-}" ]; then
        $b mkdir -p /newroot/run/systemd/resolved.conf.d
        printf '[Resolve]\nDNS=%s\nDomains=~.\n' "$sfosdns" > /newroot/run/systemd/resolved.conf.d/90-phone.conf
    fi
    $b mkdir -p /newroot/run/systemd/system/multi-user.target.wants
    $b cat > /newroot/run/systemd/system/sfos-net.service <<'UNIT'
[Unit]
Description=VirtIO network for Sailfish VM
After=connman.service sys-subsystem-net-devices-eth0.device
[Service]
Type=oneshot
ExecStart=/bin/sh /run/sfos-net
StandardOutput=journal+console
StandardError=inherit
UNIT
    $b ln -s ../sfos-net.service /newroot/run/systemd/system/multi-user.target.wants/sfos-net.service
    $b cat > /newroot/run/sfos-net <<'NET'
set -e
for n in 1 2 3 4 5; do
    if ip -4 route show default dev eth0 | grep -q '^default'; then break; fi
    sleep 1
done
# 旧镜像的 ConnMan 可能不接管虚拟以太网，此时使用 QEMU user 的默认租约。
if ! ip -4 route show default dev eth0 | grep -q '^default'; then
    ip link set eth0 up
    ip address replace 10.0.2.15/24 dev eth0
    ip route replace default via 10.0.2.2 dev eth0
fi
ip -4 -br addr show eth0
NET
    if [ -x /newroot/usr/bin/jolla-startupwizard-pre-user-session ]; then
        # The first-run wizard draws directly via EGLFS before Lipstick creates its Wayland socket.
        $b cat > /newroot/run/systemd/system/sfos-setup-check.service <<'UNIT'
[Unit]
Description=Report the first interactive Sailfish setup screen
[Service]
Type=simple
ExecStart=/bin/sh /run/sfos-setup-check
StandardOutput=journal+console
UNIT
        $b cat > /newroot/run/sfos-setup-check <<'CHECK'
for n in $(seq 1 120); do
    if pidof jolla-startupwizard-pre-user-session >/dev/null; then
        echo SAILFISH_SETUP_STARTED
        exit 0
    fi
    if pidof lipstick >/dev/null; then exit 0; fi
    sleep 2
done
CHECK
        $b ln -s ../sfos-setup-check.service /newroot/run/systemd/system/multi-user.target.wants/sfos-setup-check.service
    fi
    echo 'SAILFISH_PHONE_CONFIG=active'
fi
echo 'SAILFISH_STAGE2_ROOT_MOUNTED'
$b mount -o move /dev /newroot/dev
exec $b switch_root -c /dev/console /newroot /usr/lib/systemd/systemd
