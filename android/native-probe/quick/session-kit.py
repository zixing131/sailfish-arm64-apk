"""Add the pinned Sailfish session binaries to a prepared Qt kit, without a device root filesystem."""
import argparse
import hashlib
import io
from pathlib import Path, PurePosixPath
import re
import tarfile
import zipfile

from elftools.elf.elffile import ELFFile
import rpmfile

from prepare import ANDROID, fetch
from native_payload import VINCE_SHA256, ROOTFS


def mesa(lib):
    # These matching userspace drivers provide a software Wayland EGL compatibility test, not the Android GPU.
    packages = (
        ('libdrm-2.4.122+git1-1.7.3', '303c8fe9efb6726785f9f52c7709a4d3b6329b632baf7f63465e7d293490c11b', 'libdrm.so.2.4.0', 'libdrm.so.2'),
        ('wayland-egl-1.24.0+git1-1.9.3', '57dd46198f62ef1e4ae396644738e7e51152464f1b47b3be27a20990c5c156a0', 'libwayland-egl.so.1.24.0', 'libwayland-egl.so.1'),
        ('qt5-qtwayland-wayland_egl-5.6.3+git6-1.11.2', 'da78accaa9292527370719b56438d883d476f86314c90e6018e192cc15c7a49a', 'qt5/plugins/platforms/libqwayland-egl.so', 'libqwayland-egl.so'),
        ('qt5-qtwayland-wayland_egl-5.6.3+git6-1.11.2', 'da78accaa9292527370719b56438d883d476f86314c90e6018e192cc15c7a49a', 'qt5/plugins/wayland-graphics-integration-client/libwayland-egl.so', 'libwayland-egl.so'),
        ('mesa-llvmpipe-dri-swrast-driver-24.1.3+git1-1.9.7', '6843b287a2ce755d475e8f929e91abd1a3af504ce934945a0951d2985110d802', 'dri/swrast_dri.so', 'swrast_dri.so'),
        ('mesa-llvmpipe-libEGL-24.1.3+git1-1.9.7', '024927a78f9cab053308088cffd02f150ab30ccf8d08d821263e913551e05ba7', 'libEGL.so.1.0.0', 'libEGL.so.1'),
        ('mesa-llvmpipe-libGLESv2-24.1.3+git1-1.9.7', 'ecabd8c5f62e36340a1edf72e46c477d9ca03f2637a4238c989b2dc1faf73afa', 'libGLESv2.so.2.0.0', 'libGLESv2.so.2'),
        ('mesa-llvmpipe-libgbm-24.1.3+git1-1.9.7', 'ccb904ffaa1a75583bd06c78d58c3a7fca998ed378a5e281526af101c90c04d3', 'libgbm.so.1.0.0', 'libgbm.so.1'),
        ('mesa-llvmpipe-libglapi-24.1.3+git1-1.9.7', 'd6bd07437a2b19fbd0fcfdce18a350e901eff4d0580899195f62ecd44e746048', 'libglapi.so.0.0.0', 'libglapi.so.0'),
    )
    for package, digest, member, dest in packages:
        data = fetch(ANDROID / '.probe-build/cache', 'https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/oss/aarch64/',
                     package + '.jolla.aarch64.rpm', digest)
        with rpmfile.open(fileobj=io.BytesIO(data)) as rpm:
            (lib / dest).write_bytes(rpm.extractfile('./usr/lib64/' + member).read())

PROGRAMS = ('usr/bin/lipstick', 'usr/bin/jolla-settings', 'usr/bin/dbus-daemon', 'usr/sbin/mce')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('vince', type=Path)
    parser.add_argument('kit', type=Path)
    args = parser.parse_args()
    lib = args.kit / 'lib'
    if not (lib / 'libQt5Compositor.so.5').is_file():
        parser.error('prepare a native Qt kit first')
    headers = fetch(ANDROID / '.probe-build/cache', 'https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/',
                    'oss/aarch64/qt5-qtdbus-devel-5.6.3+git60-1.19.6.jolla.aarch64.rpm',
                    '5abbfc1abc95bf3af469dfd0aa1b0ca810b8fcdd2ac8c487c543a1e68b7f1275')
    with rpmfile.open(fileobj=io.BytesIO(headers)) as rpm:
        for member in rpm.getmembers():
            path = PurePosixPath(member.name)
            if not path.is_relative_to('usr/include/qt5/QtDBus') or '..' in path.parts:
                continue
            target = args.kit / path.relative_to('usr')
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(rpm.extractfile(member).read())

    # Resolve the dependency closure by SONAME, not by the order of files in the archive.
    providers = {}
    with args.vince.open('rb') as source:
        digest = hashlib.sha256()
        for chunk in iter(lambda: source.read(1 << 20), b''):
            digest.update(chunk)
        if digest.hexdigest() != VINCE_SHA256:
            raise ValueError('Vince digest mismatch')
        source.seek(0)
        with zipfile.ZipFile(source) as image, image.open(ROOTFS) as stream, \
                tarfile.open(fileobj=stream, mode='r|bz2', bufsize=1 << 20) as archive:
            for member in archive:
                path = member.name.removeprefix('./')
                if not member.isfile() or (path not in PROGRAMS and not re.fullmatch(r'(usr/)?lib64/[^/]+\.so(\.[^/]+)?', path)):
                    continue
                data = archive.extractfile(member).read()
                if data[:6] != b'\x7fELF\x02\x01':
                    continue
                elf = ELFFile(io.BytesIO(data))
                dynamic = elf.get_section_by_name('.dynamic')
                if not dynamic or elf.header.e_machine != 'EM_AARCH64':
                    continue
                soname = next((tag.soname for tag in dynamic.iter_tags('DT_SONAME')), PurePosixPath(path).name)
                if not re.fullmatch(r'[a-zA-Z0-9_+.-]+', soname) or soname in ('.', '..'):
                    raise ValueError(soname)
                providers[soname] = (data, {tag.needed for tag in dynamic.iter_tags('DT_NEEDED')})
    resolved = {p.name for p in lib.iterdir()} | {'ld-linux-aarch64.so.1', 'libc.so.6', 'libm.so.6'}
    needed = {PurePosixPath(p).name for p in PROGRAMS}
    extra = {}
    while needed:
        name = needed.pop()
        if name in resolved:
            continue
        if name not in providers:
            raise ValueError(f'missing runtime dependency: {name}')
        extra[name], deps = providers[name]
        resolved.add(name)
        needed.update(deps - resolved)
    for name, data in extra.items():
        (lib / name).write_bytes(data)
    mesa(lib)
    print('Extra ARM64 executables and libraries:', len(extra))


if __name__ == '__main__':
    main()
