#!/bin/busybox sh
# Sourced by the phone initramfs only for the VirGL build and boot option.
run=/newroot/run/sfos-virgl
nemo=/newroot/var/lib/environment/nemo/99-virt.conf
libs='libEGL.so.1 libGLESv2.so.2 libgbm.so.1 libglapi.so.0'
$b mkdir -p "$run/lib/dri"
for lib in $libs; do
    $b cp "/virgl/$lib" "$run/lib/"
done
$b cp /virgl/virtio_gpu_dri.so "$run/lib/dri/"
$b cp /virgl/probe "$run/"
$b chmod 755 "$run/probe"
$b mount -o bind /dev /newroot/dev
$b mount -t proc proc /newroot/proc
$b mount -t sysfs sysfs /newroot/sys
status=0
EGL_PLATFORM=drm LD_LIBRARY_PATH=/run/sfos-virgl/lib LIBGL_DRIVERS_PATH=/run/sfos-virgl/lib/dri \
    $b timeout 30 $b chroot /newroot /run/sfos-virgl/probe || status=$?
$b umount /newroot/sys
$b umount /newroot/proc
$b umount /newroot/dev
for lib in $libs; do
    [ -f "/newroot/usr/lib64/$lib" ] || status=9
done
if [ "$status" != 0 ] || [ ! -f "$nemo" ]; then
    echo "SAILFISH_VIRGL_FALLBACK=probe-$status"
else
    # Bind the matching EGL/GBM/GLES stack so even preloaded Qt processes use it.
    for lib in $libs; do
        $b mount -o bind "$run/lib/$lib" "/newroot/usr/lib64/$lib"
    done
    $b sed -i '/^GBM_ALWAYS_SOFTWARE=/d; /^LIBGL_ALWAYS_SOFTWARE=/d' /newroot/run/sfos-phone-compositor.conf
    $b sed '/^GBM_ALWAYS_SOFTWARE=/d; /^LIBGL_ALWAYS_SOFTWARE=/d' "$nemo" > "$run/nemo.conf"
    for conf in /newroot/run/sfos-phone-compositor.conf "$run/nemo.conf"; do
        echo 'LIBGL_DRIVERS_PATH=/run/sfos-virgl/lib/dri' >> "$conf"
    done
    $b mount -o bind "$run/nemo.conf" "$nemo"
    $b mkdir -p /newroot/run/udev/rules.d
    echo 'SUBSYSTEM=="drm", KERNEL=="renderD128", GROUP="video", MODE="0660"' > /newroot/run/udev/rules.d/99-sfos-virgl.rules
    # The early probe is not proof that the desktop actually loaded the same driver.
    $b mkdir -p /newroot/run/systemd/system/multi-user.target.wants
    $b cat > /newroot/run/systemd/system/sfos-virgl-check.service <<'UNIT'
[Unit]
Description=Verify Lipstick VirGL driver
[Service]
Type=simple
ExecStart=/bin/sh /run/sfos-virgl/check
StandardOutput=journal+console
UNIT
    $b ln -s ../sfos-virgl-check.service /newroot/run/systemd/system/multi-user.target.wants/sfos-virgl-check.service
    $b cat > "$run/check" <<'CHECK'
for n in $(seq 1 120); do
    for pid in $(pidof lipstick); do
        if grep -q '/virtio_gpu_dri.so' "/proc/$pid/maps"; then
            echo 'SAILFISH_VIRGL_LIPSTICK=loaded'
            exit 0
        fi
    done
    sleep 2
done
echo 'SAILFISH_VIRGL_LIPSTICK=not-confirmed'
exit 1
CHECK
    echo 'SAILFISH_VIRGL_STACK=active'
fi
