"""Select only the userspace files needed by the native test. Never unpack a flash image."""
from configparser import ConfigParser
import hashlib
from pathlib import PurePosixPath
import re
import tarfile
import zipfile

VINCE_SHA256 = '3883991fe6f8261872317f0772a47d4da00c08b9051ec1482f0b4f0e59894e04'
ROOTFS = 'sailfishos-vince-release-5.2.0.22-devel-20261030.tar.bz2'
PYTHON = 'usr/lib64/python3.11/'


def common_libraries():
    # Use the original SONAMEs for glibc, even though Android requires lib*.so filenames.
    libraries = {
        'lib/ld-linux-aarch64.so.1': 'ld-linux-aarch64.so.1',
        'lib64/libc.so.6': 'libc.so.6', 'lib64/libm.so.6': 'libm.so.6',
        'lib64/libgcc_s-13.4.0.so.1': 'libgcc_s.so.1',
        'usr/lib64/libcrypto.so.1.1.1w+git1': 'libcrypto.so.1.1',
        'usr/lib64/libssl.so.1.1.1w+git1': 'libssl.so.1.1',
    }
    for name in '''libffi.so.8.1.4 libz.so.1.3.1
            libQt5Core.so.5.6.3 libQt5Qml.so.5.6.3 libQt5Network.so.5.6.3 libstdc++.so.6.0.32
            libproxy.so.1.0.0 libdbus-1.so.3.38.3
            libicui18n.so.73.2 libicuuc.so.73.2 libicudata.so.73.2 libglib-2.0.so.0.8600.4
            libsystemd.so.0.22.0 libpcre2-8.so.0.14.0 liblzma.so.5.8.3 libcap.so.2.78
            libmount.so.1.1.0 libgcrypt.so.20.4.3 libblkid.so.1.1.0 libgpg-error.so.0.32.0'''.split():
        base, version = name.split('.so.')
        libraries['usr/lib64/' + name] = base + '.so.' + version.split('.')[0]

    return libraries


def vince_files(path, libraries, python=False):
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
                    yield libraries.pop(name), archive.extractfile(member).read()
                elif python and name.startswith(PYTHON) and name.endswith('.py'):
                    module = PurePosixPath(name[len(PYTHON):])
                    if len(module.parts) == 1 or module.parts[0] in ('encodings', 'ctypes', 'collections', 're', 'importlib'):
                        yield 'stdlib/' + str(module), archive.extractfile(member).read()
    if libraries:
        raise ValueError(f'missing runtime files: {sorted(libraries)}')


def private_timed(binary):
    # timed is not a GUI process: it opens its databases without the Qt file engine.
    paths = [b'/usr/share/tzdata-timed/country-by-mcc.data', b'/usr/share/tzdata-timed/single.data',
             b'/usr/share/tzdata-timed/zones-by-country.data']
    replacements = {path: path[1:] for path in paths}
    # Compiled std::string constructors use the original lengths when appending the zone ID.
    for suffix in (b'', b'Etc/GMT'):
        replacements[b'/usr/share/zoneinfo/' + suffix] = b'usr/share/zoneinfo//' + suffix
    replacements.update({b'/usr/share/timed/customization.data': b'timed-defaults', b'/var/lib/timed/localtime': b'timed-localtime',
                         b'/bin/sh': b''})  # Timed events must never launch Android shell commands.
    for path, target in replacements.items():
        old = path + b'\0'
        if binary.count(old) != 1 or len(target) > len(path):
            raise ValueError(f'unexpected timed path {path!r}')
        binary = binary.replace(old, target.ljust(len(old), b'\0'))
    return binary


def private_profiled(binary):
    # inotify watches both the configuration directory and its parent.
    for path in (b'/etc/profiled/[0-9][0-9].*.ini', b'/etc/profiled', b'/etc', b'/tmp'):
        old = path + b'\0'
        if binary.count(old) != 1 or b'\0' + old not in binary:
            raise ValueError(f'unexpected profiled path {path!r}')
        binary = binary.replace(old, path[1:] + b'\0\0')
    return binary


def private_ofonod(binary):
    # Only relocate complete C strings: two log messages also end in state path templates.
    state = re.findall(rb'(?<=\0)/var/lib/ofono(?:/[ -~]+)?(?=\0)', binary)
    if len(state) != 22 or len(set(state)) != 22:
        raise ValueError('unexpected ofonod state paths')
    paths = [b'/etc/ofono', b'/etc/ofono/dbusaccess.conf', b'/etc/ofono/phonesim.conf',
             b'/etc/ofono/push_forwarder.d/', b'/usr/lib64/ofono/plugins',
             b'/usr/share/mobile-broadband-provider-info/serviceproviders.xml']
    result = bytearray(binary)
    for path in paths + state:
        old = b'\0' + path + b'\0'
        start = binary.find(old)
        if start < 0 or binary.find(old, start + 1) != -1:
            raise ValueError(f'unexpected ofonod path {path!r}')
        result[start + 1:start + 1 + len(path)] = path[1:] + b'\0'
    return bytes(result)


def check_store(archive):
    launcher = 'usr/share/applications/store-client.desktop'
    qml = {entry.filename for entry in archive.infolist() if entry.file_size
           and entry.filename.startswith('usr/share/store-client/') and entry.filename.endswith('.qml')}
    if len(qml) != 50 or not {'usr/share/store-client/main.qml', 'usr/share/store-client/pages/SignInPage.qml'} <= qml:
        raise ValueError('incomplete store-client QML')
    if archive.namelist().count(launcher) != 1:
        raise ValueError('expected one store-client desktop entry')
    entry = ConfigParser(interpolation=None)
    entry.read_string(archive.read(launcher).decode('utf-8'))
    if entry.get('Desktop Entry', 'Exec', fallback=None) != 'invoker --type=silica-qt5 /usr/bin/store-client show':
        raise ValueError('unexpected store-client Exec')


def add_native(apk, path, src, verify_elf, runtime=None, quick=None):
    if quick:
        for name in ('quick', 'libQt5Quick.so.5', 'libqtquick2plugin.so', 'libqoffscreen.so',
                     'libsfosshm.so', 'libqwayland-generic.so', 'libQt5Compositor.so.5'):
            if not (quick / 'lib' / name).is_file():
                raise ValueError(f'incomplete Qt kit: missing {name}')
        files = ((p.name, p.read_bytes()) for p in sorted((quick / 'lib').iterdir()))
        apk.write(src / 'Main.qml', 'assets/Main.qml')
        apk.write(src / 'Panel.qml', 'assets/Panel.qml')
        if (quick / 'desktop.zip').is_file():
            for name in ('lipstick', 'jolla-settings', 'jolla-clock', 'jolla-gallery', 'jolla-camera', 'jolla-contacts',
                         'sailfish-tutorial', 'silicacomponentgallery-qt5', 'maliit-server', 'store-client', 'ofonod',
                         'libmaliit-plugins.so.2', 'libsfoscontacts.so', 'timed', 'libiodata-qt5.so.0', 'profiled',
                         'dbus-daemon', 'pictures', 'libtracker-parser-libicu.so', 'libsfosdata.so', 'libsfoscamera.so', 'libnss_sfos.so.2',
                         'pulseaudio', 'module-pipe-sink.so', 'module-native-protocol-unix.so', 'pacat'):
                if not (quick / 'lib' / name).is_file():
                    raise ValueError(f'incomplete desktop kit: missing {name}')
            with zipfile.ZipFile(quick / 'desktop.zip') as archive:
                check_store(archive)
            apk.write(quick / 'sbj', 'assets/sbj')
            apk.write(quick / 'desktop.zip', 'assets/desktop.zip', zipfile.ZIP_STORED)
        apk.write(quick / 'qmldir', 'assets/qmldir')
        apk.write(quick / 'LiberationSans-Regular.ttf', 'assets/LiberationSans-Regular.ttf')
        for path in sorted((quick / 'xkb').glob('*/*')):
            apk.write(path, 'assets/' + path.relative_to(quick).as_posix(), zipfile.ZIP_DEFLATED)
    else:
        libraries = common_libraries()
        libraries['usr/bin/python3.11'] = 'python3.11'
        libraries['usr/lib64/libpython3.11.so.1.0'] = 'libpython3.11.so.1.0'
        for name in ('array', 'math', 'select', 'zlib', '_socket', '_ctypes', '_struct'):
            libraries[PYTHON + 'lib-dynload/' + name + '.cpython-311-aarch64-linux-gnu.so'] = name + '.so'
        files = vince_files(path, libraries, python=True)
        apk.write(src / 'sfos_check.py', 'stdlib/sfos_check.py')

    def add(name, binary):
        if name == 'timed' and quick and (quick / 'desktop.zip').is_file():
            binary = private_timed(binary)
        if name == 'profiled' and quick and (quick / 'desktop.zip').is_file():
            binary = private_profiled(binary)
        if name == 'ofonod' and quick and (quick / 'desktop.zip').is_file():
            binary = private_ofonod(binary)
        if name == 'libnemodevicelock.so.0' and quick and (quick / 'desktop.zip').is_file():
            # Relocate only the peer socket: the app has no system /run. Android owns authentication.
            old = 'unix:path=/run/nemo-devicelock/socket'.encode('utf-16-le')
            new = 'unix:path=./rt/nemo-devicelock/socket'.encode('utf-16-le')
            if len(old) != len(new) or binary.count(old) != 1:
                raise ValueError('unexpected Nemo lock service socket')
            binary = binary.replace(old, new)
        if name == 'libsystemsettings.so.0' and quick and (quick / 'desktop.zip').is_file():
            # PartitionManager expects a readable mount table; Android has no /etc/mtab.
            if binary.count(b'/etc/mtab\0') != 1:
                raise ValueError('unexpected Sailfish mount table path')
            binary = binary.replace(b'/etc/mtab\0', b'./my-mtab\0')
        if name == 'libtinysparql-3.0.so.0' and quick and (quick / 'desktop.zip').is_file():
            # TinySPARQL loads its ICU text parser by an absolute path outside Qt's file engine.
            old = b'/usr/lib64/tinysparql-3.0/%s\0'
            if binary.count(old) != 1:
                raise ValueError('unexpected TinySPARQL parser path')
            binary = binary.replace(old, b'./%s\0'.ljust(len(old), b'\0'))
        verify_elf(binary, name)
        apk.writestr('lib/arm64-v8a/libsf_' + name + '.so', binary, zipfile.ZIP_DEFLATED)

    if runtime:
        # These three objects share GLIBC_PRIVATE symbols and must come from one build.
        with runtime as package:
            for key in ('lib/ld-linux-aarch64.so.1', 'lib64/libc.so.6', 'lib64/libm.so.6'):
                if not quick:
                    libraries.pop(key)
                name = PurePosixPath(key).name
                add(name, package.extractfile('./data/data/com.termux/files/usr/glibc/lib/' + name).read())
    for name, binary in files:
        if name.startswith('stdlib/'):
            apk.writestr(name, binary)
        else:
            add(name, binary)
