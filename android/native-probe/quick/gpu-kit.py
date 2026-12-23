"""Add pinned ARM64 ANGLE, Turnip, PanVK (Mali/MTK) and Vulkan dependencies to a session kit."""
import argparse
from importlib import import_module
import io
from pathlib import Path
import re
import stat
import tarfile
import zipfile

from elftools.elf.elffile import ELFFile
from prepare import ANDROID, fetch

deb_payload = import_module('build-probe').deb_payload
CACHE = ANDROID / '.probe-build/cache'
LIBDIR = './usr/lib/aarch64-linux-gnu/'
ANGLE = ('https://github.com/electron/electron/releases/download/v41.0.0/',
         'electron-v41.0.0-linux-arm64.zip', 'd825d1f482493a66c537e313b5f126c61c3dfb785232d33716c74afdd18833de')
TURNIP = ('https://github.com/lfdevs/mesa-for-android-container/releases/download/mesa-27.0.0-devel-20261129-r1/',
          'mesa-for-android-container_27.0.0-devel-20261129-r1_ubuntu_noble_arm64.tar.gz',
          'f87fed87f5d9ff5e9b47f97016673e35f3e64bf46d53c854618f9dfcd63e40f2')
PANVK = ('https://github.com/JimVulkan/mali-panvk/releases/download/v1.7.0/',
         'mali-panvk-glibc-r11.zip',
         '43870eb5c6ec0ec22627ccb41f77fdce77c1f0ab3d19b0dd2fb87ecf6906ff40')
DEBIAN = 'https://deb.debian.org/debian/'
# Trixie arm64: pool path, SHA-256 and regular file (not the SONAME symlink).
PACKAGES = (
    ('pool/main/v/vulkan-loader/libvulkan1_1.4.309.0-1_arm64.deb',
     'f5f576d8b9e5703702a9f3254c8c5d130bef17da9db4aecd46ba86cec7a08930', 'libvulkan.so.1.4.309'),
    ('pool/main/libx/libx11/libx11-6_1.8.12-1_arm64.deb',
     '646f2d3f2165c8eebceb7f4aaca31e97a818bb11a045964833a9f764b738bac2', 'libX11.so.6.4.0'),
    ('pool/main/libx/libxext/libxext6_1.3.4-1+b3_arm64.deb',
     '27cf208c6d2924b22ed3b9ceff304b992e1f07ef7b0ef00239585595581dac99', 'libXext.so.6.4.0'),
    ('pool/main/libx/libx11/libx11-xcb1_1.8.12-1_arm64.deb',
     '1eafaa4295e129d6a81e742ab8da43194daa6b916199923c8cef8ad358985894', 'libX11-xcb.so.1.0.0'),
    ('pool/main/libx/libxcb/libxcb1_1.17.0-2+b1_arm64.deb',
     'd0178198e80ed4cacdececabe2c112ec88c7a9258cc11a55b8e267ab14a90d82', 'libxcb.so.1.1.0'),
    ('pool/main/libx/libxau/libxau6_1.0.11-1_arm64.deb',
     'ac1061728670f4626adaa1288953a0e6fb801c9cae72ee1c3231e63e2609d23a', 'libXau.so.6.0.0'),
    ('pool/main/libx/libxdmcp/libxdmcp6_1.1.5-1_arm64.deb',
     'e10bbb0802181992ecf091e9425171850eee16068729c109214ba4924f81fb52', 'libXdmcp.so.6.0.0'),
    ('pool/main/libx/libxshmfence/libxshmfence1_1.3.3-1_arm64.deb',
     '34b494c83cebcf138d1f87c2cbdd5ee8efe9da2befbd69c2a025b0e214c64d2d', 'libxshmfence.so.1.0.0'),
    ('pool/main/libx/libxcb/libxcb-dri3-0_1.17.0-2+b1_arm64.deb',
     '247bf758dd78d6c285fdd47942ddacf4a3189fd50de4f0891c9bd9aea12da3a1', 'libxcb-dri3.so.0.1.0'),
    ('pool/main/libx/libxcb/libxcb-present0_1.17.0-2+b1_arm64.deb',
     '73521d715554a2230901d1d480465d6358b3083a5ce8801639595ffde6f31441', 'libxcb-present.so.0.0.0'),
    ('pool/main/libx/libxcb/libxcb-xfixes0_1.17.0-2+b1_arm64.deb',
     '19cdb8502827bc010993e69eaba09c670024976f7edd35b2b504bd646b141b0a', 'libxcb-xfixes.so.0.0.0'),
    ('pool/main/libx/libxcb/libxcb-sync1_1.17.0-2+b1_arm64.deb',
     'eb428ac77daac9e5eea8a4e9ba48d1d78cc8ca400e415c8e4628cc729c6f4749', 'libxcb-sync.so.1.0.0'),
    ('pool/main/libx/libxcb/libxcb-randr0_1.17.0-2+b1_arm64.deb',
     'dbeb78d1d032959fe65548758ab12bfc6bb5919ec2984c3d871496b52aef929a', 'libxcb-randr.so.0.1.0'),
    ('pool/main/libx/libxcb/libxcb-shm0_1.17.0-2+b1_arm64.deb',
     'e9e871dc5d2f9265eb5d3028f0d0545cb6f8b748a68997b4c43f5a9416c7ead7', 'libxcb-shm.so.0.0.0'),
)
HEADERS = ('pool/main/v/vulkan-loader/libvulkan-dev_1.4.309.0-1_arm64.deb',
           '3244f0422d3c5cf14f5d13bc48a0cae7786d94ea0ceff22414c094388666e70d')


def library(data, soname):
    elf = ELFFile(io.BytesIO(data))
    if (elf.elfclass != 64 or not elf.little_endian or elf['e_machine'] != 'EM_AARCH64'
            or elf['e_type'] != 'ET_DYN'):
        raise ValueError(f'not an ARM64 shared library: {soname}')
    dynamic = elf.get_section_by_name('.dynamic')
    if not dynamic or [tag.soname for tag in dynamic.iter_tags('DT_SONAME')] != [soname]:
        raise ValueError(f'expected SONAME {soname}')
    return data


def regular(tar, member):
    if not member.isfile():
        raise ValueError(f'not a regular file: {member.name}')
    return tar.extractfile(member).read()


def patch_soname(data, old_name, new_name):
    assert len(old_name) == len(new_name)
    elf = ELFFile(io.BytesIO(data))
    dynamic = elf.get_section_by_name('.dynamic')
    dynstr = elf.get_section_by_name('.dynstr')
    if not dynamic or not dynstr:
        return data
    buf = bytearray(data)
    old_b = old_name.encode('ascii') + b'\x00'
    new_b = new_name.encode('ascii')
    for tag in dynamic.iter_tags('DT_SONAME'):
        off = dynstr['sh_offset'] + tag.entry.d_val
        if bytes(buf[off:off + len(old_b)]) == old_b:
            buf[off:off + len(new_b)] = new_b
    return bytes(buf)


def dependencies():
    with zipfile.ZipFile(io.BytesIO(fetch(CACHE, *ANGLE))) as archive:
        for src, dest in (('libEGL.so', 'libangle-egl.so'), ('libGLESv2.so', 'libangle-gles.so')):
            member = archive.getinfo(src)
            if not stat.S_ISREG(member.external_attr >> 16):
                raise ValueError(f'not a regular file: {src}')
            payload = library(archive.read(member), src)
            if dest == 'libangle-egl.so':
                # Prevent glibc ld.so from matching libangle-egl.so when Gecko dlopens libEGL.so.
                payload = patch_soname(payload, 'libEGL.so', 'libAEG.so')
            yield 'lib/' + dest, payload
    with tarfile.open(fileobj=io.BytesIO(fetch(CACHE, *TURNIP)), mode='r:gz') as tar:
        name = 'libvulkan_freedreno.so'
        yield 'lib/' + name, library(regular(tar, tar.getmember(LIBDIR + name)), name)
    with zipfile.ZipFile(io.BytesIO(fetch(CACHE, *PANVK))) as archive:
        name = 'libvulkan_panfrost.so'
        member = next(m for m in archive.infolist() if m.filename.endswith('/' + name) or m.filename == name)
        yield 'lib/' + name, library(archive.read(member), name)
    for path, digest, name in PACKAGES:
        with deb_payload(fetch(CACHE, DEBIAN, path, digest)) as tar:
            soname = name.rsplit('.', 2)[0]
            yield 'lib/' + soname, library(regular(tar, tar.getmember(LIBDIR + name)), soname)
    with deb_payload(fetch(CACHE, DEBIAN, *HEADERS)) as tar:
        for member in tar:
            match = re.fullmatch(r'\./usr/(include/(?:vulkan|vk_video)/[A-Za-z0-9_]+\.h)', member.name)
            if match:
                yield match[1], regular(tar, member)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kit', type=Path)
    kit = parser.parse_args().kit.resolve()
    if not all((kit / 'lib' / name).is_file() for name in ('libEGL.so.1', 'libGLESv2.so.2')):
        parser.error('prepare a session kit with session-kit.py first')
    CACHE.mkdir(parents=True, exist_ok=True)
    pending = {}
    for name, data in dependencies():
        target = kit / name
        if target.resolve() != target:
            parser.error(f'refusing redirected path: {target}')
        if target.exists():
            if not target.is_file() or target.read_bytes() != data:
                parser.error(f'refusing to overwrite {target}')
        else:
            pending[target] = data
    for target, data in pending.items():
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open('xb') as output:
            output.write(data)
    print(f'Added {len(pending)} GPU kit files to {kit}')


if __name__ == '__main__':
    main()
