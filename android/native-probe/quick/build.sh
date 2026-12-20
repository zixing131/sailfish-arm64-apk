#!/usr/bin/env bash
set -euo pipefail
kit=${1:?Usage: build.sh <prepared-qt-directory>}
source_dir=$(dirname "$0")
qt=$kit/include/qt5
"${CXX:-aarch64-linux-gnu-g++}" "${@:2}" -O2 -std=c++14 -Wall -Wextra -fPIC -pie \
    -I"$kit/include" -I"$qt" -I"$qt/QtCore" -I"$qt/QtGui" -I"$qt/QtQml" -I"$qt/QtQuick" -I"$qt/QtNetwork" \
    "$source_dir/quick.cpp" -L"$kit/lib" -Wl,-z,max-page-size=16384 -Wl,-rpath-link,"$kit/lib" \
    -l:libQt5Quick.so.5 -l:libQt5Qml.so.5 -l:libQt5Gui.so.5 -l:libQt5Core.so.5 -o "$kit/lib/quick"
readelf -h "$kit/lib/quick" | grep AArch64
