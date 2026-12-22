"""Add the pinned Sailfish session binaries to a prepared Qt kit, without a device root filesystem."""
import argparse
import hashlib
import io
import posixpath
from pathlib import Path, PurePosixPath
import re
import tarfile
import zipfile

from elftools.elf.elffile import ELFFile
import rpmfile

import rpm_apps
from prepare import ANDROID, fetch
from native_payload import (APPS, COMM_CATALOGS, COMM_DATA, COMM_PATHS, HISTORY_DIR, HISTORY_PLUGIN,
                            GLIBC, MOZEMBED, NSS_CHECKED, SAILFISHAPP, SAILFISHAPP_SHA256,
                            WEB_DATA, WEB_QML, XUL, XUL_ELF, VINCE_SHA256, ROOTFS,
                            check_browser, check_communications, check_store, private_communication, private_ofonod)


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

PROFILE_INI = 'profiled/50.sailfish_default.ini'
OFONO_ACCESS = 'ofono/dbusaccess.conf'
STORE_ACCOUNTS = ('usr/share/accounts/providers/jolla.provider', 'usr/share/accounts/services/jolla-store.service')
PROGRAMS = ('usr/bin/lipstick', 'usr/bin/jolla-settings', 'usr/bin/dbus-daemon', 'usr/sbin/mce')
HISTORY_SOURCE = 'usr/lib64/voicecall/plugins/' + HISTORY_PLUGIN
TRUST_MODULE = 'usr/lib64/pkcs11/p11-kit-trust.so'
SAILFISHAPP_SOURCE = 'usr/lib64/libsailfishapp.so.1.2.17'


def write_resource(archive, path, binary, source_paths):
    # Regular zones can be hard links to files in these trees. Filter only the output name.
    if path.startswith(('usr/share/zoneinfo/posix/', 'usr/share/zoneinfo/right/')):
        return
    # Native 2x artwork wins regardless of archive order, including theme aliases.
    if path.startswith('usr/share/themes/sailfish-default/silica/z1.5/') and path.endswith('.png'):
        path = path.replace('/z1.5/', '/z2.0/', 1)
        if path in source_paths:
            return
        from PIL import Image
        with Image.open(io.BytesIO(binary)) as source:
            size = (round(source.width * 4 / 3), round(source.height * 4 / 3))
            image = source.convert('RGBA').resize(size, Image.Resampling.LANCZOS)
            out = io.BytesIO()
            image.save(out, format='PNG')
        binary = out.getvalue()
    # These images are already compressed; don't deflate and then inflate them on every desktop start.
    method = zipfile.ZIP_STORED if path.endswith(('.jpg', '.png')) else zipfile.ZIP_DEFLATED
    if path in STORE_ACCOUNTS:
        path = zipfile.ZipInfo(path)
        path.create_system = 3
        path.external_attr = (0o100444 << 16) | 1
    archive.writestr(path, binary, compress_type=method)


def sdk_headers(kit, directory, package, digest):
    headers = fetch(ANDROID / '.probe-build/cache', 'https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/',
                    'oss/aarch64/' + package + '.jolla.aarch64.rpm', digest)
    with rpmfile.open(fileobj=io.BytesIO(headers)) as rpm:
        for member in rpm.getmembers():
            path = PurePosixPath(member.name)
            if directory == 'glib-2.0' and path == PurePosixPath('usr/lib64/glib-2.0/include/glibconfig.h'):
                path = PurePosixPath('usr/include/glib-2.0/glibconfig.h')
            if not path.is_relative_to('usr/include/' + directory) or '..' in path.parts:
                continue
            target = kit / path.relative_to('usr')
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(rpm.extractfile(member).read())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('vince', type=Path)
    parser.add_argument('kit', type=Path)
    parser.add_argument('--desktop', action='store_true', help='Stage Lipstick and bundled Sailfish applications, QML and plugins')
    args = parser.parse_args()
    lib = args.kit / 'lib'
    if not (lib / 'libQt5Compositor.so.5').is_file():
        parser.error('prepare a native Qt kit first')
    sdk_headers(args.kit, 'qt5/QtDBus', 'qt5-qtdbus-devel-5.6.3+git60-1.19.6',
                '5abbfc1abc95bf3af469dfd0aa1b0ca810b8fcdd2ac8c487c543a1e68b7f1275')
    if args.desktop:
        sdk_headers(args.kit, 'qt5/QtMultimedia', 'qt5-qtmultimedia-devel-5.6.2+git34-1.13.1',
                    '912f86392d6f83296c0bb94db9ee4681ddd79e853968ffac8e372f0186b58933')
        sdk_headers(args.kit, 'glib-2.0', 'glib2-devel-2.86.4+git1-1.10.3',
                    '714c967602e9f93b7e854db5b883d7db58f67ff172aff02a9e1af7dca9b1bbf2')
        sdk_headers(args.kit, 'tinysparql-3.0', 'tinysparql-devel-3.9.2+git1-1.1.3',
                    '7dfa99792242f212fd715e5bbe239128a924914de1a6b8ba010ff801d3c2e237')
        specs = fetch(ANDROID / '.probe-build/cache', 'https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/',
                      'oss/aarch64/qt5-qmake-5.6.3+git60-1.19.6.jolla.aarch64.rpm',
                      '7e92d5a3ee128693d4da7226f56e51869a0bd405525ca0cc17821906bcde1cf1')
        with rpmfile.open(fileobj=io.BytesIO(specs)) as rpm:
            for spec in ('linux-g++', 'common/c89', 'common/posix'):
                target = args.kit / 'mkspecs' / spec / 'qplatformdefs.h'
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(rpm.extractfile(f'./usr/share/qt5/mkspecs/{spec}/qplatformdefs.h').read())

    # Resolve the dependency closure by SONAME, not by the order of files in the archive.
    providers = {}
    modules = ('libprotocol-native.so', 'module-native-protocol-unix.so', 'module-pipe-sink.so', 'module-suspend-on-idle.so')
    programs = PROGRAMS
    if args.desktop:
        programs += ('usr/libexec/dconf-service', 'usr/bin/dconf', 'usr/bin/timed', 'usr/bin/profiled', 'usr/sbin/ofonod',
                     'usr/bin/fileoperationsd', 'usr/bin/signond', 'usr/bin/jolla-signon-ui', 'usr/bin/signonpluginprocess',
                     'usr/lib64/signon/liboauth2plugin.so', 'usr/lib64/signon/libpasswordplugin.so',
                     'usr/bin/jolla-startupwizard', 'usr/bin/maliit-server',
                     'usr/libexec/mission-control-5', 'usr/bin/commhistoryd', 'usr/bin/voicecall-manager',
                     'usr/lib64/tinysparql-3.0/libtracker-parser-libicu.so',
                     'usr/lib64/gio/modules/libdconfsettings.so', 'usr/bin/pulseaudio', 'usr/bin/pacat', 'usr/bin/curl')
        programs += tuple('usr/lib64/pulse-17.0/modules/' + name for name in modules)
        programs += tuple('usr/bin/' + app for app in APPS if 'usr/bin/' + app not in PROGRAMS)
        # Gecko and NSS load some of these by filename, not via DT_NEEDED.
        programs += tuple(XUL + name for name in XUL_ELF)
        programs += tuple('usr/lib64/' + name + '.so' for name in NSS_CHECKED) + ('usr/lib64/libnssckbi.so',)
    app_dirs = tuple('usr/share/' + ('voicecall-ui-jolla' if app == 'voicecall-ui' else app) + '/' for app in APPS)
    comm_zh = {f'usr/share/translations/{name}-zh_CN.qm' for name in COMM_CATALOGS}
    app_inputs = {path for app in APPS for path in rpm_apps.paths(app)} | {rpm_apps.DB}
    originals = {}
    plugins = {}
    web_plugins = {}
    trust_link = False
    aliases = {}
    resources = {}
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
                if args.desktop and path in app_inputs:
                    if path in originals or member.type not in (tarfile.REGTYPE, tarfile.AREGTYPE) or member.sparse is not None:
                        raise ValueError(f'invalid or duplicate RPM input: {path}')
                    originals[path] = archive.extractfile(member).read()
                    if path not in programs:
                        continue
                if args.desktop and path == 'usr/lib64/libnssckbi.so':
                    if trust_link or not member.issym() or member.linkname != 'pkcs11/p11-kit-trust.so':
                        raise ValueError('unexpected NSS trust module link')
                    trust_link = True
                    continue
                if args.desktop and (path in WEB_DATA or path.startswith(MOZEMBED)):
                    if member.isdir():
                        continue
                    if (member.type not in (tarfile.REGTYPE, tarfile.AREGTYPE) or member.sparse is not None
                            or '..' in path or '\\' in path or path in resources):
                        raise ValueError(f'invalid browser resource: {path}')
                    content = archive.extractfile(member).read()
                    if content.startswith(b'\x7fELF'):
                        raise ValueError(f'unexpected browser ELF resource: {path}')
                    resources[path] = content
                    continue
                if args.desktop and path.startswith('usr/share/zoneinfo/'):
                    if '..' in path or '\\' in path:
                        raise ValueError(path)
                    if member.issym() or member.islnk():
                        base = posixpath.dirname(path) if member.issym() else ''
                        target = posixpath.normpath(posixpath.join(base, member.linkname)).lstrip('/')
                        if target.startswith('usr/share/zoneinfo/'):
                            aliases[path] = target
                    elif member.isfile():
                        zone = archive.extractfile(member).read()
                        if zone.startswith(b'TZif'):
                            resources[path] = zone
                    continue
                if args.desktop and (member.issym() or member.islnk()) and path.startswith(('usr/lib64/qt5/qml/', 'usr/share/themes/')):
                    base = posixpath.dirname(path) if member.issym() else ''
                    target = posixpath.normpath(posixpath.join(base, member.linkname)).lstrip('/')
                    if '..' in PurePosixPath(path).parts or '\\' in path or not target.startswith(('usr/lib64/qt5/qml/', 'usr/share/themes/')):
                        raise ValueError(f'invalid desktop link {path}')
                    aliases[path] = target
                    continue
                if not member.isfile():
                    continue
                plugin = False
                if args.desktop and path.startswith(app_dirs + ('usr/share/lipstick/', 'usr/share/lipstick-jolla-home-qt5/',
                        'usr/share/tzdata-timed/', 'usr/share/jolla-startupwizard/', 'usr/share/maliit/plugins/com/jolla/',
                        'usr/lib64/maliit/plugins/jolla-keyboard.qml', 'usr/lib64/qt5/plugins/contacts/',
                        'usr/lib64/qt5/plugins/platforminputcontexts/libmaliitplatforminputcontextplugin.so',
                        'usr/lib64/qt5/plugins/audio/libqtmedia_pulse.so',
                        'usr/share/themes/', 'usr/share/icons/hicolor/', 'usr/share/ambience/',
                        'usr/share/translations/', 'usr/lib64/qt5/qml/', 'usr/lib64/qt5/plugins/imageformats/',
                        'usr/lib64/qt5/plugins/sqldrivers/', 'usr/share/glib-2.0/schemas/')):
                    if '..' in PurePosixPath(path).parts or '\\' in path:
                        raise ValueError(path)
                    if path.startswith(('usr/lib64/qt5/qml/Sailfish/Web', 'usr/lib64/qt5/qml/QtQuick.2/')) and not path.startswith(WEB_QML):
                        continue
                    if (path.startswith('usr/share/translations/') and path not in comm_zh
                            and not path.endswith(('_zh_CN.qm', '_en.qm', '_en_US.qm', '_en_GB.qm'))):
                        continue
                    plugin = bool(re.search(r'\.so(?:\.[0-9]+)*$', path))
                    if not plugin:
                        resources[path] = archive.extractfile(member).read()
                        continue
                elif args.desktop and path in ('etc/' + PROFILE_INI, 'etc/' + OFONO_ACCESS):
                    resources['usr/share/' + path[4:]] = archive.extractfile(member).read()
                    continue
                elif args.desktop and (path in STORE_ACCOUNTS or path in COMM_DATA or path in (
                        'etc/dconf/db/vendor', 'etc/dconf/db/vendor-variant', 'etc/dconf/db/nemo')):
                    resources[path] = archive.extractfile(member).read()
                    continue
                elif args.desktop and path in (HISTORY_SOURCE, TRUST_MODULE):
                    name = HISTORY_PLUGIN if path == HISTORY_SOURCE else 'libnssckbi.so'
                    if name in providers:
                        raise ValueError(f'duplicate plugin: {name}')
                elif path not in programs and not re.fullmatch(r'(usr/)?lib64/(pulseaudio/)?[^/]+\.so(\.[^/]+)?', path):
                    continue
                data = originals[path] if path in originals else archive.extractfile(member).read()
                if data[:6] != b'\x7fELF\x02\x01':
                    continue
                elf = ELFFile(io.BytesIO(data))
                dynamic = elf.get_section_by_name('.dynamic')
                if not dynamic or elf.header.e_machine != 'EM_AARCH64':
                    continue
                soname = next((tag.soname for tag in dynamic.iter_tags('DT_SONAME')), PurePosixPath(path).name)
                if not re.fullmatch(r'[a-zA-Z0-9_+.-]+', soname) or soname in ('.', '..'):
                    raise ValueError(soname)
                if args.desktop and (path == SAILFISHAPP_SOURCE or soname == SAILFISHAPP):
                    if (path != SAILFISHAPP_SOURCE or soname != SAILFISHAPP or soname in providers
                            or hashlib.sha256(data).hexdigest() != SAILFISHAPP_SHA256):
                        raise ValueError(f'unexpected Sailfish application library: {path}')
                    print(f'{path}: SONAME {soname}')
                provider = (data, {tag.needed for tag in dynamic.iter_tags('DT_NEEDED')})
                if plugin and path.startswith(WEB_QML):
                    if path in web_plugins:
                        raise ValueError(f'duplicate browser plugin: {path}')
                    web_plugins[path] = provider
                    continue
                if plugin:
                    soname = f'plugin{len(plugins)}'
                    plugins[soname] = path
                elif path == TRUST_MODULE:
                    soname = 'libnssckbi.so'
                providers[soname] = provider
    if args.desktop:
        # Append after Qt plugins so their existing IDs stay stable. DesktopFiles binds this one private link.
        history = f'plugin{len(plugins)}'
        plugins[history] = HISTORY_DIR + '/' + HISTORY_PLUGIN
        providers[history] = providers.pop(HISTORY_PLUGIN)
        if not trust_link or 'libnssckbi.so' not in providers:
            raise ValueError('missing NSS trust module')
        for path in sorted(web_plugins):
            name = f'plugin{len(plugins)}'
            plugins[name] = path
            providers[name] = web_plugins[path]
    resolved = {p.name for p in lib.iterdir()} | {'ld-linux-aarch64.so.1', 'libc.so.6', 'libm.so.6'}
    needed = {PurePosixPath(p).name for p in programs} | set(plugins)
    if args.desktop:
        # Separately installed apps depend on the framework, not the bundled application list.
        if SAILFISHAPP in resolved:
            raise ValueError(f'expected a fresh desktop kit without {SAILFISHAPP}')
        needed.add(SAILFISHAPP)
    extra = {}
    while needed:
        name = needed.pop()
        if name in resolved:
            continue
        if GLIBC.match(name):
            raise ValueError(f'unexpected glibc dependency: {name}')
        if name not in providers:
            raise ValueError(f'missing runtime dependency: {name}')
        extra[name], deps = providers[name]
        resolved.add(name)
        needed.update(deps - resolved)
    if args.desktop:
        if app_inputs - originals.keys():
            raise ValueError(f'missing RPM inputs: {sorted(app_inputs - originals.keys())}')
        for app in APPS:
            binary, desktop = rpm_apps.paths(app)
            if extra.get(app) != originals[binary]:
                raise ValueError(f'not staging original application: {app}')
            resources[desktop] = originals[desktop]
        records = rpm_apps.headers(originals.pop(rpm_apps.DB))
        resources['usr/share/sailfish-native/applications.tsv'] = rpm_apps.applications(APPS, originals, records)
        # Keep the original ELF in the kit; verify the payload relocation before writing it.
        private_ofonod(extra['ofonod'] if 'ofonod' in extra else (lib / 'ofonod').read_bytes())
        for name in COMM_PATHS:
            private_communication(name, extra[name] if name in extra else (lib / name).read_bytes())
    for name, data in extra.items():
        (lib / name).write_bytes(data)
    mesa(lib)
    if args.desktop:
        for name in ('usr/share/lipstick-jolla-home-qt5/compositor.qml', 'usr/share/lipstick-jolla-home-qt5/main.qml',
                     'usr/share/jolla-settings/settings.qml', 'usr/share/jolla-clock/clock.qml',
                     'usr/share/jolla-gallery/gallery.qml', 'usr/share/jolla-camera/camera.qml', 'usr/share/jolla-contacts/contacts.qml',
                     'usr/share/sailfish-tutorial/main.qml', 'usr/share/silicacomponentgallery-qt5/componentgallery.qml',
                     'usr/share/silicacomponentgallery-qt5/pages/MainPage.qml', 'usr/share/translations/tutorial_eng_en.qm',
                     'usr/lib64/maliit/plugins/jolla-keyboard.qml', 'usr/share/maliit/plugins/com/jolla/layouts/en.qml',
                     'usr/share/tzdata-timed/country-by-mcc.data', 'usr/share/tzdata-timed/zones-by-country.data',
                     'usr/share/tzdata-timed/single.data', 'usr/share/' + PROFILE_INI, 'usr/lib64/qt5/qml/Sailfish/Silica/qmldir'):
            if name not in resources:
                raise ValueError(f'missing resource {name}')
        for name in ('contacts/libqtcontacts_sqlite.so', 'platforminputcontexts/libmaliitplatforminputcontextplugin.so',
                     'audio/libqtmedia_pulse.so'):
            if 'usr/lib64/qt5/plugins/' + name not in plugins.values():
                raise ValueError(f'missing desktop plugin {name}')
        source_paths = resources.keys() | aliases.keys()
        with zipfile.ZipFile(args.kit / 'desktop.zip', 'x', zipfile.ZIP_DEFLATED) as data:
            for path, binary in resources.items():
                write_resource(data, path, binary, source_paths)
            ids = {path: name for name, path in plugins.items()}
            for path, name in ids.items():
                if path.endswith('.so'):
                    data.writestr(path, name)
            for path, target in aliases.items():
                if path.endswith('.so'):
                    data.writestr(path, ids[target])
                elif target in resources:
                    write_resource(data, path, resources[target], source_paths)
            check_store(data)
            check_communications(data, lib)
            check_browser(data, lib)
            names = set(data.namelist())
            for zone in ('UTC', 'Etc/GMT', 'Asia/Shanghai', 'America/Anchorage'):
                if 'usr/share/zoneinfo/' + zone not in names:
                    raise ValueError(f'missing reference timezone: {zone}')
        print('Qt assets:', len(resources), 'plugins:', len(plugins))
    print('Extra ARM64 executables and libraries:', len(extra))


if __name__ == '__main__':
    main()
