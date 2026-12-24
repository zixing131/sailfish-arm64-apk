#!/usr/bin/env bash
set -euo pipefail
kit=${1:?Usage: build.sh <prepared-qt-directory> [cross compiler flags...]}
source_dir=$(dirname "$0")
qt=$kit/include/qt5
includes=(-I"$kit/include" -I"$qt" -I"$qt/QtCore" -I"$qt/QtGui" -I"$qt/QtQml" -I"$qt/QtQuick" -I"$qt/QtCompositor/5.6.3")
cxx=("${CXX:-aarch64-linux-gnu-g++}" "${@:2}" -O2 -std=c++14 -Wall -Wextra -fPIC "${includes[@]}" -L"$kit/lib" -Wl,-z,max-page-size=16384 -Wl,-rpath-link,"$kit/lib")
# Sailfish 5.2.0.22 ships libstdc++.so.6.0.32 (GCC 13.4, max CXXABI_1.3.14).
# GCC 14+ emits __cxa_call_terminate@CXXABI_1.3.15 for noexcept landing pads; link a local shim so GCC 14/15 builds run cleanly.
cat > "$kit/cxa_compat.cpp" <<'EOF'
extern "C" {
void *__cxa_begin_catch(void *) noexcept;
[[noreturn]] void _ZSt9terminatev() noexcept;
[[noreturn]] void __cxa_call_terminate(void *ue_header) noexcept {
    __cxa_begin_catch(ue_header);
    _ZSt9terminatev();
}
}
EOF
"${CXX:-aarch64-linux-gnu-g++}" "${@:2}" -O2 -fPIC -c "$kit/cxa_compat.cpp" -o "$kit/cxa_compat.o"
cxa_compat=("$kit/cxa_compat.o")
common=(-l:libQt5Compositor.so.5 -l:libwayland-server.so.0 -l:libQt5Gui.so.5 -l:libQt5Core.so.5)
# Run the matching vendor Qt meta-object compiler on the build machine only.
chmod +x "$kit/tools/ld-linux-aarch64.so.1" "$kit/tools/moc"
runner=()
if [[ $(uname -m) != aarch64 ]]; then runner=("${QEMU_AARCH64:-qemu-aarch64}"); fi
"${runner[@]}" "$kit/tools/ld-linux-aarch64.so.1" --library-path "$kit/tools:$kit/lib" "$kit/tools/moc" \
    "${includes[@]}" "$source_dir/shm.cpp" -o "$kit/shm.moc"
"${cxx[@]}" -shared -Wl,-z,defs -I"$kit" "$source_dir/shm.cpp" "${common[@]}" -l:libGLESv2.so.2 -o "$kit/lib/libsfosshm.so"
if [[ -f $kit/desktop.zip ]]; then
    if [[ -f $kit/lib/libvulkan_freedreno.so ]]; then
        cc=("${CC:-aarch64-linux-gnu-gcc}" "${@:2}" -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -I"$kit/include" -L"$kit/lib" -Wl,-z,max-page-size=16384)
        "${cc[@]}" -fPIC -shared -pthread -Wl,-z,defs,-soname,libEGL.so.1 "$source_dir/angle-wayland.c" \
            -l:libangle-gles.so -ldl -o "$kit/lib/libangle-wayland.so"
        "${cc[@]}" -fPIE -pie "$source_dir/gpucheck.c" -l:libvulkan.so.1 -o "$kit/tools/gpucheck"
    fi
    "${cxx[@]}" -shared -Wl,-z,defs,-soname,libnss_sfos.so.2 "$source_dir/resolver.cpp" -o "$kit/lib/libnss_sfos.so.2"
    "${CC:-aarch64-linux-gnu-gcc}" "${@:2}" -O2 -Wall -Wextra -static -Wl,-z,max-page-size=16384 \
        "$source_dir/signonpluginwrap.c" -o "$kit/lib/signonpluginwrap"
    "${CC:-aarch64-linux-gnu-gcc}" "${@:2}" -O2 -Wall -Wextra -static -Wl,-z,max-page-size=16384 \
        "$source_dir/rpmshim.c" -o "$kit/lib/rpm"
    "${CC:-aarch64-linux-gnu-gcc}" "${@:2}" -O2 -Wall -Wextra -static -Wl,-z,max-page-size=16384 \
        "$source_dir/xdgopen.c" -o "$kit/lib/xdg-open"
    "${CC:-aarch64-linux-gnu-gcc}" "${@:2}" -O2 -Wall -Wextra -static -Wl,-z,max-page-size=16384 \
        "$source_dir/invoker.c" -o "$kit/lib/invoker"
    "${CC:-aarch64-linux-gnu-gcc}" "${@:2}" -O2 -Wall -Wextra -static -Wl,-z,max-page-size=16384 \
        "$source_dir/python3wrap.c" -o "$kit/lib/python3wrap"
    "${cxx[@]}" -pie -I"$qt/QtNetwork" -I"$qt/QtDBus" "$source_dir/sfos-cli.cpp" \
        -l:libQt5Network.so.5 -l:libQt5DBus.so.5 -l:libQt5Core.so.5 -o "$kit/lib/sfos-cli"
    "${cxx[@]}" -shared -Wl,-z,defs -pthread "$source_dir/contacts-ipc.cpp" "${cxa_compat[@]}" -o "$kit/lib/libsfoscontacts.so"
    "${CC:-aarch64-linux-gnu-gcc}" "${@:2}" -O2 -Wall -Wextra -fPIC -shared -pthread -Wl,-z,max-page-size=16384 \
        "$source_dir/sfosfs.c" -ldl -o "$kit/lib/libsfosfs.so"
    "${CC:-aarch64-linux-gnu-gcc}" "${@:2}" -O2 -U_FORTIFY_SOURCE -Wall -Wextra -fPIC -shared -pthread -Wl,-z,max-page-size=16384 \
        "$source_dir/kbase_compat.c" -ldl -o "$kit/lib/libsfoskbase.so"
    "${CC:-aarch64-linux-gnu-gcc}" "${@:2}" -O2 -Wall -Wextra -fPIC -shared -Wl,-z,max-page-size=16384,-soname,libhybris-common.so.1 \
        "$source_dir/sfoshybris.c" -o "$kit/lib/libhybris-common.so.1"
    "${cxx[@]}" -shared -Wl,-z,defs -pthread "$source_dir/fastcomp.cpp" \
        -l:libQt5Quick.so.5 -l:libQt5Gui.so.5 -l:libQt5Core.so.5 -l:libEGL.so.1 -l:libGLESv2.so.2 -ldl -o "$kit/lib/libsfoscomp.so"
    "${cxx[@]}" -pie -I"$qt/QtNetwork" -I"$qt/QtDBus" "$source_dir/bluez-test.cpp" \
        -l:libQt5Qml.so.5 -l:libQt5Network.so.5 -l:libQt5DBus.so.5 -l:libQt5Core.so.5 -o "$kit/tools/bluez-test"
    "${cxx[@]}" -pie -I"$qt/QtNetwork" -I"$qt/QtDBus" "$source_dir/networkcheck.cpp" \
        -l:libQt5Qml.so.5 -l:libQt5Network.so.5 -l:libQt5DBus.so.5 -l:libQt5Core.so.5 -o "$kit/tools/networkcheck"
    "${cxx[@]}" -pie -I"$qt/QtNetwork" "$source_dir/alarmcheck.cpp" \
        -l:libQt5Qml.so.5 -l:libQt5Network.so.5 -l:libQt5Core.so.5 -o "$kit/tools/alarmcheck"
    media=(-I"$qt/QtMultimedia" -I"$qt/QtNetwork")
    "${runner[@]}" "$kit/tools/ld-linux-aarch64.so.1" --library-path "$kit/tools:$kit/lib" "$kit/tools/moc" \
        "${includes[@]}" "${media[@]}" "$source_dir/camera.cpp" -o "$kit/camera.moc"
    media+=(-l:libQt5Multimedia.so.5 -l:libQt5Network.so.5 -l:libQt5Gui.so.5 -l:libQt5Core.so.5)
    "${cxx[@]}" -shared -Wl,-z,defs -I"$kit" "$source_dir/camera.cpp" "${media[@]}" -o "$kit/lib/libsfoscamera.so"
    for check in cameracheck audiocheck; do
        "${cxx[@]}" -pie "$source_dir/$check.cpp" "${media[@]}" -o "$kit/tools/$check"
    done
    "${cxx[@]}" -pie -DQT_NO_KEYWORDS -I"$qt/QtNetwork" -I"$kit/include/glib-2.0" -I"$kit/include/tinysparql-3.0" "$source_dir/pictures.cpp" \
        -l:libtinysparql-3.0.so.0 -l:libgio-2.0.so.0 -l:libgobject-2.0.so.0 -l:libglib-2.0.so.0 \
        -l:libQt5Network.so.5 -l:libQt5Gui.so.5 -l:libQt5Core.so.5 -o "$kit/lib/pictures"
    "${cxx[@]}" -pie -I"$qt/QtNetwork" -I"$qt/QtDBus" "$source_dir/contacts-init.cpp" \
        -l:libQt5Qml.so.5 -l:libQt5DBus.so.5 -l:libQt5Core.so.5 -l:libsqlite3.so.0 -o "$kit/lib/contacts-init"
    for check in gallerycheck contactscheck; do
        "${cxx[@]}" -pie -I"$qt/QtNetwork" "$source_dir/$check.cpp" \
            -l:libQt5Qml.so.5 -l:libQt5Gui.so.5 -l:libQt5Core.so.5 -o "$kit/tools/$check"
    done
    paths=(-I"$qt/QtNetwork" -I"$qt/QtDBus" -I"$kit/mkspecs/linux-g++" -I"$qt/QtCore/5.6.3" -I"$qt/QtCore/5.6.3/QtCore" -I"$qt/QtGui/5.6.3")
    "${runner[@]}" "$kit/tools/ld-linux-aarch64.so.1" --library-path "$kit/tools:$kit/lib" "$kit/tools/moc" \
        "${includes[@]}" "${paths[@]}" "$source_dir/assets.cpp" -o "$kit/assets.moc"
    "${cxx[@]}" -shared -Wl,-z,defs "${paths[@]}" -I"$kit" "$source_dir/assets.cpp" \
        -l:liblipstick-qt5.so.0 -l:libQt5Compositor.so.5 -l:libwayland-server.so.0 \
        -l:libQt5Quick.so.5 -l:libQt5Qml.so.5 -l:libwayland-client.so.0 -l:libQt5Gui.so.5 -l:libQt5Network.so.5 \
        -l:libQt5DBus.so.5 -l:libmlite5.so.0 -l:libGLESv2.so.2 -l:libQt5Core.so.5 -ldl -o "$kit/lib/libsfosdata.so"
fi
session=()
if [[ -f $kit/lib/dbus-daemon ]]; then
    "${runner[@]}" "$kit/tools/ld-linux-aarch64.so.1" --library-path "$kit/tools:$kit/lib" "$kit/tools/moc" \
        "${includes[@]}" -I"$qt/QtDBus" "$source_dir/keyguard.h" -o "$kit/moc_keyguard.cpp"
    session=(-DSFOS_SESSION -I"$qt/QtDBus" -I"$qt/QtNetwork" "$source_dir/session.cpp" "$source_dir/keyguard.cpp" "$kit/moc_keyguard.cpp" -l:libQt5DBus.so.5 -l:libQt5Network.so.5 -l:libGLESv2.so.2)
fi
"${cxx[@]}" -pie -pthread "$source_dir/quick.cpp" "$source_dir/wayland.cpp" "${cxa_compat[@]}" "${session[@]}" "${common[@]}" \
    -l:libQt5Quick.so.5 -l:libQt5Qml.so.5 -o "$kit/lib/quick"
"${cxx[@]}" -shared -Wl,-z,defs -I"$qt/QtNetwork" "$source_dir/signonnet.cpp" \
    -l:libQt5Network.so.5 -l:libQt5Core.so.5 -o "$kit/lib/libsfosnet.so"
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -fPIC -pie -Wl,-z,max-page-size=16384 \
    "$source_dir/rpmdec.c" -L"$kit/lib" -l:libz.so.1 -l:libzstd.so.1 -l:liblzma.so.5 -o "$kit/lib/rpmdec"
readelf -h "$kit/lib/quick" | grep AArch64
