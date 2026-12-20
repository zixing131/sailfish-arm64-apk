"""Prepare pinned Qt 5.6.3 headers and Sailfish ARM64 runtime files for a native window."""
import argparse
import io
from pathlib import Path, PurePosixPath
import sys

import rpmfile

ANDROID = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ANDROID))
sys.path.insert(0, str(ANDROID.parent / 'guest'))
from native_payload import common_libraries, vince_files
from virt_fixture import fetch

RPM = {
    'qt5-qtcore-devel-5.6.3+git60-1.19.6': '479167c2e1bedf928d6e4fb93c81925e9deb5b889830f1933200ec00b06c90b1',
    'qt5-qtgui-devel-5.6.3+git60-1.19.6': '52291e688dded336ea5918357297450bf2d37d96ccd88476ea27f5f7dd9a26de',
    'qt5-qtnetwork-devel-5.6.3+git60-1.19.6': 'ef4a2c1110ee2b8df466e22a7ef1c49b8bdf82a2b5b3862bc8a14e8fb4dc9754',
    'qt5-qtdeclarative-devel-5.6.3+git28-1.9.3': 'fb39948b0265444184348abffc994d8f3905947e3b9850dce6e1f56522c5c2ab',
    'qt5-qtdeclarative-qtquick-devel-5.6.3+git28-1.9.3': '60696a422244c26def7fd36731883bb0c0a12fa6b55b65eef5ef9257f8a98bba',
    'qt5-plugin-platform-offscreen-5.6.3+git60-1.19.6': '024bb16ad6e06a88f94b4747ab39d930534a2f7dd736e900514b0f93839f5c46',
    'mesa-llvmpipe-libEGL-devel-24.1.3+git1-1.9.7': '147450e7fe65f5d16bf7f13529d0ce3c56e5d7815c0457adbfdb135e74189f24',
    'mesa-llvmpipe-libGLESv2-devel-24.1.3+git1-1.9.7': '1b344f0559fadda3e449d0988f5f96dc1898d96d602aca89359d3eceaf5e432b',
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('vince', type=Path)
    parser.add_argument('out', type=Path)
    args = parser.parse_args()
    cache = ANDROID / '.probe-build/cache'
    cache.mkdir(exist_ok=True, parents=True)
    lib = args.out / 'lib'
    lib.mkdir(parents=True)
    for package, digest in RPM.items():
        data = fetch(cache, 'https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/oss/aarch64/',
                     package + '.jolla.aarch64.rpm', digest)
        with rpmfile.open(fileobj=io.BytesIO(data)) as rpm:
            for member in rpm.getmembers():
                name = PurePosixPath(member.name)
                if '..' in name.parts or name.is_absolute():
                    raise ValueError(name)
                if name.is_relative_to('usr/include'):
                    dest = args.out / name.relative_to('usr')
                elif name.name == 'libqoffscreen.so':
                    dest = lib / name.name
                else:
                    continue
                dest.parent.mkdir(parents=True, exist_ok=True)
                data = rpm.extractfile(member).read()
                if name.name == 'qtypetraits.h':
                    # Clang 20+ rejects Qt 5.6's out-of-range enum conversion in constant expressions.
                    original = b'template <typename T>\nstruct is_unsigned\n    : integral_constant<bool, (T(0) < T(-1))> {};'
                    if data.count(original) != 1:
                        raise ValueError('unexpected Qt type traits header')
                    data = data.replace(original, b'''template <typename T, bool = __is_enum(T)>
struct is_unsigned : integral_constant<bool, (T(0) < T(-1))> {};
template <typename T>
struct is_unsigned<T, true> : is_unsigned<__underlying_type(T)> {};''')
                dest.write_bytes(data)
    files = common_libraries()
    for key in ('lib/ld-linux-aarch64.so.1', 'lib64/libc.so.6', 'lib64/libm.so.6'):
        del files[key]
    for name in ('libQt5Quick.so.5.6.3', 'libQt5Gui.so.5.6.3', 'libfreetype.so.6.20.5', 'libfontconfig.so.1.12.0',
                 'libpng16.so.16.58.0', 'libGLESv2.so.2.0.0', 'libhybris-common.so.1.0.0', 'libexpat.so.1.11.2', 'libbz2.so.1.0.8'):
        stem, version = name.split('.so.')
        files['usr/lib64/' + name] = stem + '.so.' + version.split('.')[0]
    for name in ('qmldir', 'libqtquick2plugin.so'):
        files['usr/lib64/qt5/qml/QtQuick.2/' + name] = name
    for name, data in vince_files(args.vince, files):
        ((args.out if name == 'qmldir' else lib) / name).write_bytes(data)
    print('Qt runtime:', lib)


if __name__ == '__main__':
    main()
