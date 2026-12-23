"""Select only the userspace files needed by the native test. Never unpack a flash image."""
from configparser import ConfigParser
import hashlib
from pathlib import PurePosixPath
import re
import struct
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


APPS = ('jolla-settings', 'jolla-clock', 'jolla-gallery', 'jolla-camera', 'jolla-contacts',
        'sailfish-tutorial', 'silicacomponentgallery-qt5', 'store-client', 'voicecall-ui', 'jolla-messages', 'sailfish-browser')
SAILFISHAPP = 'libsailfishapp.so.1'
SAILFISHAPP_SHA256 = '42648e7d23d86829d58a25233eac6ca7a1e744ca71c273d25b7782a4561b4b44'
MEECALC = 'harbour-meecalc'
MEECALC_ELF_SHA256 = '7f18911d67a5d23a077df17312e9e460302ee5821514d66e538c133eef0d2d4d'
MEECALC_ASSETS_SHA256 = '4ebc8ffd1c377874047d2af5ead31c79ddffe66af2a40e5f166a95b28296b01f'
SAILFISHCLUB = 'harbour-sailfishclub-repo'
SAILFISHCLUB_ELF_SHA256 = 'b7522ac7596b5c7a7c213ea19992f36e6e8ce762d3255cb5f0f052ff5e691664'
SAILFISHCLUB_ASSETS_SHA256 = 'c1f1efc49b37f8e9cbe6c6b5066f438e7ce803e7e6256c32a1c62e756e3e9b6b'
FILEOPERATIONS = 'fileoperationsd'
FILEOPERATIONS_SHA256 = '8f7e78623ea962b68353ce5dc9fdf57154a5c93692b3d44f0522b10880be2054'
SIGNON_BINS = ('signond', 'jolla-signon-ui', 'signonpluginprocess', 'signonpluginwrap', 'libsfosnet.so',
               'liboauth2plugin.so', 'libpasswordplugin.so',
               'libsignon-extension.so.1', 'libsignon-plugins.so.1', 'libsignon-plugins-common.so.1',
               'libjollasignontrampolineservice-qt5.so.0')
XUL = 'usr/lib64/xulrunner-qt5-115.40.0/'
XUL_ELF = ('libxul.so', 'liblgpllibs.so', 'libmozavcodec.so', 'libmozavutil.so', 'plugin-container')
WEB_QML = ('usr/lib64/qt5/qml/Qt5Mozilla/', 'usr/lib64/qt5/qml/Sailfish/WebView/', 'usr/lib64/qt5/qml/Sailfish/WebEngine/')
MOZEMBED = 'usr/lib64/mozembedlite/'
NSS_CHECKED = ('libfreebl3', 'libfreeblpriv3', 'libnssdbm3', 'libsoftokn3')
WEB_DATA = (XUL + 'omni.ja', XUL + 'dependentlibs.list', XUL + 'platform.ini',
            'usr/share/pki/ca-trust-source/ca-bundle.trust.p11-kit', *('usr/lib64/' + n + '.chk' for n in NSS_CHECKED))
GLIBC = re.compile(r'^(?:ld[.-]|lib(?:c|m|mvec|dl|rt|pthread|resolv|anl|util|thread_db|BrokenLocale|c_malloc_debug|'
                   r'nss_(?!sfos\.)\w+|memusage|pcprofile|SegFault)(?:\.so(?:\.|$)|-\d))')

HISTORY_PLUGIN = 'libvoicecall-commhistory-plugin.so'
HISTORY_DIR = 'usr/share/voicecall/plugins'
COMM_DATA = ('usr/share/telepathy/clients/CommHistory.client', 'usr/share/telepathy/clients/qmlmessages.client',
             'usr/share/cell-broadcast-provider-info/channels.json',
             'usr/share/cell-broadcast-provider-info/attention-tones/cellbroadcast-attention-853-960.ogg')
COMM_CATALOGS = ('voicecall', 'messages', 'sailfish_messages', 'commhistoryd')
COMM_PATHS = {
    # The private Mission Control plugin directory stays empty: no ring or account providers.
    'mission-control-5': (b'/usr/lib64/mission-control-plugins.0',),
    'voicecall-manager': (b'/usr/lib64/voicecall/plugins', b'/usr/share/cell-broadcast-provider-info/channels.json',
                          b'/usr/share/cell-broadcast-provider-info/attention-tones/'),
    'commhistoryd': (b'/usr/share/translations',),
    'voicecall-ui': (b'/usr/share/translations',),
    'jolla-messages': (b'/usr/share/translations',),
}


def private_communication(name, binary):
    # Keep UI QML URLs absolute for the Qt resource engine. Daemons use the private working directory.
    for path in COMM_PATHS[name]:
        target = HISTORY_DIR.encode('ascii') if path == b'/usr/lib64/voicecall/plugins' else path[1:]
        old = b'\0' + path + b'\0'
        start = binary.find(old)
        if start < 0 or binary.find(old, start + 1) >= 0 or len(target) > len(path):
            raise ValueError(f'unexpected {name} path {path!r}')
        binary = binary.replace(old, (b'\0' + target).ljust(len(old), b'\0'))
    return binary


def check_communications(archive, lib):
    names = archive.namelist()
    if len(names) != len(set(names)):
        raise ValueError('duplicate desktop resource')
    rows = archive.read('usr/share/sailfish-native/applications.tsv').decode('ascii').splitlines(keepends=True)
    if ([row.split('\t')[0] for row in rows] != list(APPS)
            or any(not re.fullmatch(r'[\w.+-]+\t[\w.+-]+\t[\w.+:~^-]+\taarch64\n', row) for row in rows)
            or {p for p in names if p.startswith('usr/share/applications/')} != {f'usr/share/applications/{a}.desktop' for a in APPS}):
        raise ValueError('invalid installed applications catalog')
    for app, command in (('voicecall-ui', '/usr/bin/voicecall-ui'),
                         ('jolla-messages', '/usr/bin/sailjail -- /usr/bin/jolla-messages')):
        entry = ConfigParser(interpolation=None)
        entry.read_string(archive.read(f'usr/share/applications/{app}.desktop').decode('utf-8'))
        if entry.get('Desktop Entry', 'Exec', fallback=None) != command:
            raise ValueError(f'unexpected {app} Exec')
    for directory, main, count in (('voicecall-ui-jolla', 'main.qml', 50), ('jolla-messages', 'messages.qml', 35)):
        prefix = f'usr/share/{directory}/'
        qml = [n for n in names if n.startswith(prefix) and n.endswith('.qml') and archive.getinfo(n).file_size]
        if prefix + main not in qml or len(qml) != count:
            raise ValueError(f'incomplete {directory} QML')
    for path in COMM_DATA + ('usr/share/voicecall-ui-jolla/common/CallHistory.js', 'usr/share/voicecall-ui-jolla/common/qmldir'):
        if not archive.getinfo(path).file_size:
            raise ValueError(f'empty communication resource: {path}')
    for catalog in COMM_CATALOGS:
        for suffix in ('_eng_en.qm', '-zh_CN.qm'):
            if not archive.getinfo('usr/share/translations/' + catalog + suffix).file_size:
                raise ValueError(f'empty translation: {catalog}{suffix}')
    link = HISTORY_DIR + '/' + HISTORY_PLUGIN
    if [n for n in names if n.startswith(HISTORY_DIR + '/')] != [link]:
        raise ValueError('expected only the local history plugin')
    plugin = archive.read(link).decode('ascii')
    if (not re.fullmatch(r'plugin[0-9]{1,4}', plugin) or hashlib.sha256((lib / plugin).read_bytes()).hexdigest()
            != 'b4ebfa10a8298bd9e9bd680b269b61ff3aa7823e04164c2ee010229ec6f1aeb1'):
        raise ValueError('unexpected voicecall history plugin')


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


def check_browser(archive, lib):
    entry = ConfigParser(interpolation=None)
    entry.read_string(archive.read('usr/share/applications/sailfish-browser.desktop').decode('utf-8'))
    if entry.get('Desktop Entry', 'Exec', fallback=None) != '/usr/bin/invoker --type=browser,silica-qt5 -A -- /usr/bin/sailfish-browser %U':
        raise ValueError('unexpected sailfish-browser Exec')
    names = archive.namelist()
    for prefix, count in (('usr/share/sailfish-browser/', 64), (MOZEMBED, 67), (WEB_QML, 70)):
        if sum(p.startswith(prefix) and archive.getinfo(p).file_size > 0 for p in names) != count:
            raise ValueError(f'incomplete browser resources: {prefix}')
    for path in (*WEB_DATA, 'usr/share/sailfish-browser/browser.qml', MOZEMBED + 'components/EmbedLiteJSComponents.manifest'):
        if not archive.getinfo(path).file_size:
            raise ValueError(f'empty browser resource: {path}')
    if archive.read(XUL + 'dependentlibs.list').splitlines() != [b'liblgpllibs.so', b'libxul.so']:
        raise ValueError('unexpected XUL dependencies')
    plugins = sorted(p for p in names if p.startswith(WEB_QML) and p.endswith('.so'))
    if len(plugins) != 6 or any(archive.read(p) != f'plugin{i}'.encode() for i, p in enumerate(plugins, 107)):
        raise ValueError('unexpected browser plugin mapping')
    for name in ('sailfish-browser', *XUL_ELF, 'libnssckbi.so', 'libnss3.so', 'libnssutil3.so', 'libssl3.so', 'libsmime3.so',
                 'libnspr4.so', 'libplc4.so', 'libplds4.so', *(n + '.so' for n in NSS_CHECKED),
                 'libsailfishbrowser.so.3', 'libsailfishwebengine.so.1', 'libqt5embedwidget.so.1',
                 *(archive.read(p).decode('ascii') for p in plugins)):
        path = lib / name
        if path.is_symlink() or not path.is_file():
            raise ValueError(f'missing browser ELF: {name}')
        with path.open('rb') as stream:
            header = stream.read(20)
        if header[:6] != b'\x7fELF\x02\x01' or header[18:] != b'\xb7\0':
            raise ValueError(f'invalid browser ELF: {name}')
    if any(GLIBC.match(p.name) for p in lib.iterdir()):
        raise ValueError('unexpected glibc runtime in desktop lib')


def _patch_angle_egl_soname(data):
    if len(data) < 64 or data[:4] != b'\x7fELF' or data[4] != 2 or data[5] != 1:
        return data
    e_shoff = struct.unpack_from('<Q', data, 40)[0]
    e_shentsize, e_shnum = struct.unpack_from('<HH', data, 58)
    secs = [struct.unpack_from('<IIQQQQI', data, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    buf = bytearray(data)
    changed = False
    for _, sh_type, _, _, sh_offset, sh_size, sh_link in secs:
        if sh_type == 6:  # SHT_DYNAMIC
            str_off = secs[sh_link][4]
            for q in range(sh_offset, sh_offset + sh_size, 16):
                tag, val = struct.unpack_from('<qQ', buf, q)
                if tag == 0:
                    break
                if tag == 14:  # DT_SONAME
                    off = str_off + val
                    if bytes(buf[off:off + 10]) == b'libEGL.so\x00':
                        buf[off:off + 9] = b'libAEG.so'
                        changed = True
    return bytes(buf) if changed else data


def add_native(apk, path, src, verify_elf, runtime=None, quick=None):
    if quick:
        for name in ('quick', 'libQt5Quick.so.5', 'libqtquick2plugin.so', 'libqoffscreen.so',
                     'libsfosshm.so', 'libqwayland-generic.so', 'libQt5Compositor.so.5'):
            if not (quick / 'lib' / name).is_file():
                raise ValueError(f'incomplete Qt kit: missing {name}')
        gpu = ('libangle-egl.so', 'libangle-gles.so', 'libangle-wayland.so', 'libvulkan_freedreno.so', 'libvulkan.so.1')
        drivers = [name for name in gpu if (quick / 'lib' / name).is_file()]
        if drivers and len(drivers) != len(gpu):
            raise ValueError('incomplete ANGLE kit: run gpu-kit.py and rebuild with build.sh')
        files = ((p.name, _patch_angle_egl_soname(p.read_bytes()) if p.name == 'libangle-egl.so' else p.read_bytes())
                 for p in sorted((quick / 'lib').iterdir()))
        apk.write(src / 'Main.qml', 'assets/Main.qml')
        apk.write(src / 'Panel.qml', 'assets/Panel.qml')
        if (quick / 'desktop.zip').is_file():
            for name in (*APPS, MEECALC, SAILFISHCLUB, FILEOPERATIONS, 'rpmdec', 'rpm', 'xdg-open', 'invoker', 'python3wrap', 'python3.11', 'libpython3.11.so.1.0', 'libcrypt.so.2', 'libgirepository-1.0.so.1', 'sfos-sshd', 'sfos-sh', 'sfos-su', 'sfos-cli', 'busybox', 'libsfosroot.so', 'libsfosfs.so', 'libsfoscomp.so', 'ambienced', 'ambience-wallpaper-tool', 'libmpris-qt5.so.1', 'libmpris-qt5-qml-plugin.so', *SIGNON_BINS, 'lipstick', 'maliit-server', 'ofonod', 'mission-control-5', 'commhistoryd', 'voicecall-manager', 'contacts-init',
                         SAILFISHAPP, 'libvoicecall.so.1', 'libmission-control-plugins.so.0', 'libtelepathy-glib.so.0', 'libdbus-glib-1.so.2',
                         'libmaliit-plugins.so.2', 'libsfoscontacts.so', 'timed', 'libiodata-qt5.so.0', 'profiled',
                         'dbus-daemon', 'pictures', 'libtracker-parser-libicu.so', 'libsfosdata.so', 'libsfoscamera.so', 'libqconnmanbearer.so', 'libnss_sfos.so.2',
                         'pulseaudio', 'module-pipe-sink.so', 'module-native-protocol-unix.so', 'pacat'):
                if not (quick / 'lib' / name).is_file():
                    raise ValueError(f'incomplete desktop kit: missing {name}')
            if not (quick / 'accounts.zip').is_file():
                raise ValueError('incomplete desktop kit: missing accounts.zip')
            apk.write(quick / 'accounts.zip', 'assets/accounts.zip', zipfile.ZIP_STORED)
            framework = quick / 'lib' / SAILFISHAPP
            if framework.is_symlink() or hashlib.sha256(framework.read_bytes()).hexdigest() != SAILFISHAPP_SHA256:
                raise ValueError(f'unexpected desktop library: {SAILFISHAPP}')
            fileops = quick / 'lib' / FILEOPERATIONS
            if fileops.is_symlink() or hashlib.sha256(fileops.read_bytes()).hexdigest() != FILEOPERATIONS_SHA256:
                raise ValueError(f'unexpected desktop service: {FILEOPERATIONS}')
            meecalc_bin = quick / 'lib' / MEECALC
            if meecalc_bin.is_symlink() or hashlib.sha256(meecalc_bin.read_bytes()).hexdigest() != MEECALC_ELF_SHA256:
                raise ValueError(f'unexpected bundled app binary: {MEECALC}')
            meecalc_zip = quick / 'meecalc.zip'
            if not meecalc_zip.is_file() or hashlib.sha256(meecalc_zip.read_bytes()).hexdigest() != MEECALC_ASSETS_SHA256:
                raise ValueError('missing or unexpected meecalc.zip')
            apk.write(meecalc_zip, 'assets/meecalc.zip', zipfile.ZIP_STORED)
            club_bin = quick / 'lib' / SAILFISHCLUB
            if club_bin.is_symlink() or hashlib.sha256(club_bin.read_bytes()).hexdigest() != SAILFISHCLUB_ELF_SHA256:
                raise ValueError(f'unexpected bundled app binary: {SAILFISHCLUB}')
            club_zip = quick / 'sailfishclub.zip'
            if not club_zip.is_file() or hashlib.sha256(club_zip.read_bytes()).hexdigest() != SAILFISHCLUB_ASSETS_SHA256:
                raise ValueError('missing or unexpected sailfishclub.zip')
            apk.write(club_zip, 'assets/sailfishclub.zip', zipfile.ZIP_STORED)
            with zipfile.ZipFile(quick / 'desktop.zip') as archive:
                check_store(archive)
                check_communications(archive, quick / 'lib')
                check_browser(archive, quick / 'lib')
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
        if name in COMM_PATHS and quick and (quick / 'desktop.zip').is_file():
            binary = private_communication(name, binary)
        if name == 'libqt5embedwidget.so.1':
            # Qt sees the APK's read-only loader directory. Only relocate the XRE fallback, not DT_RPATH.
            old = b'/usr/lib64/xulrunner-qt5-115.40.0'
            marker = old + b'\0' * 7 + b'BUILD_GRE_HOME\0'
            if binary.count(marker) != 1:
                raise ValueError('unexpected QtMozEmbed runtime root')
            binary = binary.replace(marker, b'/proc/self/cwd'.ljust(len(old), b'\0') + marker[len(old):])
        if name in ('libsailfishbrowser.so.3', 'libsailfishwebengine.so.1'):
            old = b'/usr/lib64/mozembedlite'
            if binary.count(old) != 1:
                raise ValueError('unexpected WebEngine component root')
            binary = binary.replace(old, b'/proc/self/cwd/mozembed')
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
        if name == 'libssusysinfo.so.1' and quick and (quick / 'desktop.zip').is_file():
            # libssusysinfo reads release and board files via POSIX I/O outside Qt's file engine.
            for path in (b'/etc/hw-release', b'/etc/os-release', b'/etc/ssu/ssu.ini',
                         b'/usr/share/ssu/board-mappings.d/*.ini'):
                old = b'\0' + path + b'\0'
                if binary.count(old) != 1:
                    raise ValueError(f'unexpected ssusysinfo path {path!r}')
                binary = binary.replace(old, b'\0' + path[1:] + b'\0\0')
        if name == 'libssu.so.1' and quick and (quick / 'desktop.zip').is_file():
            # Keep SSU config, board mappings, machine-id and cache inside the private session root.
            for path in (b'/etc/hw-release', b'/etc/machine-id', b'/etc/ssu/ssu.ini', b'/etc/unique-id',
                         b'/usr/share/ssu/board-mappings.d', b'/usr/share/ssu/features.d', b'/usr/share/ssu/repos.d',
                         b'/usr/share/ssu/ssu-defaults.ini', b'/var/cache/ssu/board-mappings.ini',
                         b'/var/cache/ssu/features.ini', b'/var/cache/ssu/repos.ini', b'/var/lib/dbus/machine-id'):
                old = b'\0' + path + b'\0'
                if binary.count(old) != 1:
                    raise ValueError(f'unexpected ssu path {path!r}')
                binary = binary.replace(old, b'\0' + path[1:] + b'\0\0')
        if name == 'libcontentaction5.so.0' and quick and (quick / 'desktop.zip').is_file():
            # Route ContentAction launcher calls through our PATH invoker shim instead of /usr/bin/invoker.
            old = b'\0/usr/bin/invoker\0'
            if binary.count(old) != 1:
                raise ValueError('unexpected ContentAction invoker path')
            binary = binary.replace(old, b'\0invoker' + b'\0' * (len(old) - 8))
        if name == 'libnssckbi.so' and quick and (quick / 'desktop.zip').is_file():
            # Point p11-kit-trust at the session-local Android CA bundle so Gecko/Browser verifies HTTPS.
            old = b'\0/etc/pki/ca-trust/source:/usr/share/pki/ca-trust-source\0'
            if binary.count(old) != 1:
                raise ValueError('unexpected p11-kit-trust path')
            new = b'\0' + b'etc/pki/ca-trust/source'.ljust(len(old) - 2, b'\0') + b'\0'
            binary = binary.replace(old, new)
        verify_elf(binary, name)
        apk.writestr('lib/arm64-v8a/libsf_' + name + '.so', binary, zipfile.ZIP_DEFLATED)

    if runtime:
        # These objects share GLIBC_PRIVATE symbols and must come from one build.
        objects = ('lib/ld-linux-aarch64.so.1', 'lib64/libc.so.6', 'lib64/libm.so.6')
        if quick and ((quick / 'lib/libvulkan_freedreno.so').is_file()
                      or (quick / 'lib/libvulkan_panfrost.so').is_file()):
            objects += ('lib64/libdl.so.2', 'lib64/libpthread.so.0')
        with runtime as package:
            for key in objects:
                if not quick:
                    libraries.pop(key)
                name = PurePosixPath(key).name
                add(name, package.extractfile('./data/data/com.termux/files/usr/glibc/lib/' + name).read())
    for name, binary in files:
        if name.startswith('stdlib/'):
            apk.writestr(name, binary)
        else:
            add(name, binary)
