#!/usr/bin/env bash
set -euo pipefail
kit=${1:?Usage: build.sh <prepared-qt-directory> [cross compiler flags...]}
source_dir=$(dirname "$0")
qt=$kit/include/qt5
includes=(-I"$kit/include" -I"$qt" -I"$qt/QtCore" -I"$qt/QtGui" -I"$qt/QtQml" -I"$qt/QtQuick" -I"$qt/QtCompositor/5.6.3")
cxx=("${CXX:-aarch64-linux-gnu-g++}" "${@:2}" -O2 -std=c++14 -Wall -Wextra -fPIC "${includes[@]}" -L"$kit/lib" -Wl,-z,max-page-size=16384 -Wl,-rpath-link,"$kit/lib")
common=(-l:libQt5Compositor.so.5 -l:libwayland-server.so.0 -l:libQt5Gui.so.5 -l:libQt5Core.so.5)
# Run the matching vendor Qt meta-object compiler on the build machine only.
chmod +x "$kit/tools/ld-linux-aarch64.so.1" "$kit/tools/moc"
runner=()
if [[ $(uname -m) != aarch64 ]]; then runner=("${QEMU_AARCH64:-qemu-aarch64}"); fi
"${runner[@]}" "$kit/tools/ld-linux-aarch64.so.1" --library-path "$kit/tools:$kit/lib" "$kit/tools/moc" \
    "${includes[@]}" "$source_dir/shm.cpp" -o "$kit/shm.moc"
"${cxx[@]}" -shared -Wl,-z,defs -I"$kit" "$source_dir/shm.cpp" "${common[@]}" -l:libGLESv2.so.2 -o "$kit/lib/libsfosshm.so"
session=()
if [[ -f $kit/lib/dbus-daemon ]]; then
    session=(-DSFOS_SESSION -I"$qt/QtDBus" "$source_dir/session.cpp" -l:libQt5DBus.so.5 -l:libGLESv2.so.2)
fi
"${cxx[@]}" -pie "$source_dir/quick.cpp" "$source_dir/wayland.cpp" "${session[@]}" "${common[@]}" \
    -l:libQt5Quick.so.5 -l:libQt5Qml.so.5 -o "$kit/lib/quick"
readelf -h "$kit/lib/quick" | grep AArch64
