#!/usr/bin/env bash
# Run in the pinned Termux tree. Only stage binaries for this APK, not .deb packages.
set -euo pipefail
mkdir -p output/virgl
q=packages/qemu-system-x86-64-headless
v=packages/virglrenderer
e=packages/libepoxy
# QEMU uses the Android loader. The standard Termux patch targets desktop GLVND.
rm "$e/libepoxy-1.5.3_src_dispatch_common.c.patch"
sed -i 's/-Dglx=yes/-Dglx=no/;s/-Dx11=true/-Dx11=false/' "$e/build.sh"
# The embedded renderer has its own static epoxy. Its constructor normally tests
# argv[0] for the standalone vtest server, which is not involved here.
sed -i 's/vrend_mode_init(getprogname());/vrend_mode_init("virgl_test_server_android");/' "$v/0000-add-runtime-mode-flag.patch"
sed -i '/^+static char / {s/libEGL.so.1/libEGL.so/g;s/libGLESv1_CM.so.1/libGLESv1_CM.so/g;s/libGLESv2.so.2/libGLESv2.so/g;s/libGL.so.1/libGLESv2.so/g;s/libOpenGL.so.0/libGLESv2.so/g;}' "$v/0003-use-angle.patch"
sed -i 's/-Dvenus=true/-Dvenus=false/' "$v/build.sh"
for lib in epoxy virglrenderer; do
    pkg=libepoxy
    if [[ $lib == virglrenderer ]]; then pkg=virglrenderer; fi
    cat >> "packages/$pkg/build.sh" <<'RECIPE'
termux_step_post_make_install() {
    local name=libepoxy
    if [[ $TERMUX_PKG_NAME == virglrenderer ]]; then name=libvirglrenderer; fi
    local src="$TERMUX_PREFIX/lib/$name.so" soname
    soname=$(readelf -d "$src" | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p')
    test -n "$soname"
    "$STRIP" -o "$TERMUX_SCRIPTDIR/output/virgl/$soname" "$src"
    exit 0
}
RECIPE
    ./scripts/run-docker.sh ./build-package.sh -I -f -a aarch64 "$pkg"
done
sed -i 's/^TERMUX_PKG_DEPENDS="/TERMUX_PKG_DEPENDS="libepoxy, virglrenderer, /;s/--disable-sdl /--enable-opengl --enable-virglrenderer --enable-dbus-display --disable-werror --disable-sdl /;s/--target-list="$QEMU_TARGETS"/--target-list=aarch64-softmmu/' "$q/build.sh"
cat >> "$q/build.sh" <<'RECIPE'
termux_step_make() {
    make -j "$TERMUX_PKG_MAKE_PROCESSES" qemu-system-aarch64
    local binary=qemu-system-aarch64
    if [[ -f build/qemu-system-aarch64 ]]; then binary=build/qemu-system-aarch64; fi
    "$STRIP" -o "$TERMUX_SCRIPTDIR/output/virgl/libqemu_virgl.so" "$binary"
    exit 0
}
RECIPE
sed -i '/^termux_step_pre_configure() {/a\    python3 "$TERMUX_SCRIPTDIR/sfos/patch-qemu.py"' "$q/build.sh"
./scripts/run-docker.sh ./build-package.sh -I -f -a aarch64 qemu-system-x86-64-headless
for f in output/virgl/*; do readelf -d "$f" | grep NEEDED; done
grep -aq 'SFOS_VIRGL_SCANOUT' output/virgl/libqemu_virgl.so
grep -aq 'virtio-gpu-gl-pci' output/virgl/libqemu_virgl.so
