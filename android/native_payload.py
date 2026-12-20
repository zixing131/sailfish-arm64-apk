"""Select only the userspace files needed by the native test. Never unpack a flash image."""
import hashlib
from pathlib import PurePosixPath
import tarfile
import zipfile

VINCE_SHA256 = '3883991fe6f8261872317f0772a47d4da00c08b9051ec1482f0b4f0e59894e04'
ROOTFS = 'sailfishos-vince-release-5.2.0.22-devel-20261030.tar.bz2'
PYTHON = 'usr/lib64/python3.11/'


def add_native(apk, path, src, verify_elf, runtime=None):
    # Use the original SONAMEs for glibc, even though Android requires lib*.so filenames.
    libraries = {
        'lib/ld-linux-aarch64.so.1': 'ld-linux-aarch64.so.1',
        'usr/bin/python3.11': 'python3.11',
        'lib64/libc.so.6': 'libc.so.6', 'lib64/libm.so.6': 'libm.so.6',
        'lib64/libgcc_s-13.4.0.so.1': 'libgcc_s.so.1',
        'usr/lib64/libpython3.11.so.1.0': 'libpython3.11.so.1.0',
        'usr/lib64/libcrypto.so.1.1.1w+git1': 'libcrypto.so.1.1',
        'usr/lib64/libssl.so.1.1.1w+git1': 'libssl.so.1.1',
    }
    for name in ('array', 'math', 'select', 'zlib', '_socket', '_ctypes', '_struct'):
        libraries[PYTHON + 'lib-dynload/' + name + '.cpython-311-aarch64-linux-gnu.so'] = name + '.so'
    for name in '''libffi.so.8.1.4 libz.so.1.3.1
            libQt5Core.so.5.6.3 libQt5Qml.so.5.6.3 libQt5Network.so.5.6.3 libstdc++.so.6.0.32
            libproxy.so.1.0.0 libdbus-1.so.3.38.3
            libicui18n.so.73.2 libicuuc.so.73.2 libicudata.so.73.2 libglib-2.0.so.0.8600.4
            libsystemd.so.0.22.0 libpcre2-8.so.0.14.0 liblzma.so.5.8.3 libcap.so.2.78
            libmount.so.1.1.0 libgcrypt.so.20.4.3 libblkid.so.1.1.0 libgpg-error.so.0.32.0'''.split():
        base, version = name.split('.so.')
        libraries['usr/lib64/' + name] = base + '.so.' + version.split('.')[0]

    if runtime:
        # These three objects share GLIBC_PRIVATE symbols and must come from one build.
        with runtime as package:
            for key in ('lib/ld-linux-aarch64.so.1', 'lib64/libc.so.6', 'lib64/libm.so.6'):
                name = libraries.pop(key)
                binary = package.extractfile('./data/data/com.termux/files/usr/glibc/lib/' + name).read()
                verify_elf(binary, name)
                apk.writestr('lib/arm64-v8a/libsf_' + name + '.so', binary, zipfile.ZIP_DEFLATED)

    with path.open('rb') as source:
        digest = hashlib.sha256()
        for chunk in iter(lambda: source.read(1 << 20), b''):
            digest.update(chunk)
        if digest.hexdigest() != VINCE_SHA256:
            raise ValueError('expected the pinned Vince 5.2.0.22 devel 20261030 ZIP')
        source.seek(0)
        with zipfile.ZipFile(source) as image, image.open(ROOTFS) as stream, \
                tarfile.open(fileobj=stream, mode='r|bz2', bufsize=1 << 20) as archive:
            for member in archive:
                name = member.name.removeprefix('./')
                if not member.isfile():
                    continue
                if name in libraries:
                    binary = archive.extractfile(member).read()
                    verify_elf(binary, name)
                    target = 'lib/arm64-v8a/libsf_' + libraries.pop(name) + '.so'
                    apk.writestr(target, binary, zipfile.ZIP_DEFLATED)
                elif name.startswith(PYTHON) and name.endswith('.py'):
                    module = PurePosixPath(name[len(PYTHON):])
                    if len(module.parts) == 1 or module.parts[0] in ('encodings', 'ctypes', 'collections', 're', 'importlib'):
                        apk.writestr('stdlib/' + str(module), archive.extractfile(member).read())
    if libraries:
        raise ValueError(f'missing runtime files: {sorted(libraries)}')
    apk.write(src / 'sfos_check.py', 'stdlib/sfos_check.py')
