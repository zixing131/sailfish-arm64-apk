#!/usr/bin/env bash
set -euo pipefail
[[ $(uname -m) == aarch64 ]]
work=$(mktemp -d)
out=$PWD/out/guest
mkdir -p "$out"
curl --fail --location --retry 3 https://archive.mesa3d.org/mesa-24.1.3.tar.xz -o "$work/mesa.tar.xz"
echo "63236426b25a745ba6aa2d6daf8cd769d5ea01887b0745ab7124d2ef33a9020d  $work/mesa.tar.xz" | sha256sum -c -
tar -C "$work" -xf "$work/mesa.tar.xz"
meson setup "$work/build" "$work/mesa-24.1.3" --prefix=/run/sfos-virgl --libdir=lib --buildtype=release --strip \
    -Dplatforms=wayland -Dgallium-drivers=virgl -Dvulkan-drivers=[] -Dllvm=disabled -Dglx=disabled \
    -Degl=enabled -Dgles1=disabled -Dgles2=enabled -Dgbm=enabled -Dglvnd=disabled \
    -Dgallium-va=disabled -Dgallium-vdpau=disabled -Dlibunwind=disabled -Dbuild-tests=false
ninja -C "$work/build" -j "$(nproc)"
DESTDIR="$work/stage" meson install -C "$work/build" --no-rebuild
lib=$work/stage/run/sfos-virgl/lib
for f in libEGL.so.1 libGLESv2.so.2 libgbm.so.1 libglapi.so.0 dri/virtio_gpu_dri.so; do
    cp -L "$lib/$f" "$out/"
done
cc -Wall -Werror -O2 guest/virgl/probe.c -o "$out/probe" -lEGL -lGLESv2 -lgbm
for f in "$out"/*; do
    readelf -h "$f" | grep AArch64
    readelf -d "$f" | grep NEEDED
done
