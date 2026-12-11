#!/usr/bin/env bash
set -euo pipefail
root=$1
if ! chroot "$root" getent passwd 100000 >/dev/null; then
    chroot "$root" groupadd -g 100000 defaultuser
    chroot "$root" useradd -m -u 100000 -g 100000 -G users,video,audio,input,privileged defaultuser
fi
chroot "$root" /usr/lib/startup/create-home 100000
chroot "$root" /usr/lib/startup/hw-groups 100000
chroot "$root" dconf update
install -d "$root/etc/qt5" "$root/var/lib/environment/compositor" "$root/etc/systemd/system/multi-user.target.wants"
cat > "$root/etc/qt5/eglfs-kms.json" <<'EOF'
{"device":"/dev/dri/card0","hwcursor":false}
EOF
# 客体直接使用 virtio DRM，不依赖宿主 Wayland 或手机的 GPU 驱动。
cat > "$root/var/lib/environment/compositor/99-virt.conf" <<'EOF'
QT_QPA_PLATFORM=eglfs
QT_QPA_EGLFS_INTEGRATION=eglfs_kms
QT_QPA_EGLFS_KMS_CONFIG=/etc/qt5/eglfs-kms.json
EGL_PLATFORM=drm
GBM_ALWAYS_SOFTWARE=1
LIPSTICK_OPTIONS="--wayland-socket-name /run/display/wayland-0"
EOF
# 串口输入只接收关机指令，不在 APK 中开放 root 登录。
ln -sf /dev/null "$root/etc/systemd/system/serial-getty@ttyAMA0.service"
cat > "$root/etc/systemd/system/sailfish-vm-power.service" <<'EOF'
[Unit]
Description=Sailfish VM shutdown channel
After=dev-ttyAMA0.device

[Service]
Type=simple
StandardInput=tty-force
TTYPath=/dev/ttyAMA0
ExecStart=/bin/sh -c 'while read -r line; do if [ "$$line" = SAILFISH_VM_POWEROFF ]; then exec /usr/bin/systemctl --no-block poweroff; fi; done'
EOF
ln -sf ../sailfish-vm-power.service "$root/etc/systemd/system/multi-user.target.wants/sailfish-vm-power.service"
ln -sf /usr/lib/systemd/system/graphical.target "$root/etc/systemd/system/default.target"
cat > "$root/etc/systemd/system/sailfish-vm-desktop.service" <<'EOF'
[Unit]
Description=Check Sailfish VM desktop

[Service]
Type=simple
ExecStart=/bin/sh -c 'for n in $$(seq 1 55); do if test -S /run/display/wayland-0 && pidof lipstick >/dev/null; then chvt 7; mcetool --unblank-screen; sleep 5; loginctl list-sessions; journalctl -b --no-pager _COMM=lipstick -n 70; echo SAILFISH_DESKTOP_READY; exit 0; fi; sleep 2; done; systemctl --no-pager status start-user-session.service mce.service; loginctl list-sessions; journalctl -b --no-pager -n 200; exit 1'
StandardOutput=journal+console
StandardError=inherit
EOF
ln -s ../sailfish-vm-desktop.service "$root/etc/systemd/system/multi-user.target.wants/sailfish-vm-desktop.service"
