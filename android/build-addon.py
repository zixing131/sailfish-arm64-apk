"""Build the standalone MeeCalc data APK from the pinned Sailfish RPM.

Python 3.11+: python -m pip install rpmfile zstandard (if not already available).
The original APK uses Windows Python 3.14 with zlib-ng 2.2.4.
"""

import argparse
import configparser
import hashlib
import io
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parent / '.probe-build'
WORK = ROOT / 'addon-builder'
RPM = ROOT / 'sw-meecalc.rpm'
MAIN = ROOT / 'sailfish-native-desktop.apk'
OUTPUT = ROOT / 'sailfish-addon-meecalc.apk'
RPM_SHA = '05e4cc7e993f933d72bed34dca727209cfc7c364e20fc9d2c401e652634a4c6f'
VERSION = '1.0.10-1.3.1.jolla'
RPM_URL = ('https://repo.sailfishos.org/obs/sailfishos:/chum/4.5.0.24_aarch64/aarch64/'
           f'harbour-meecalc-{VERSION}.aarch64.rpm')
BIN = 'usr/bin/harbour-meecalc'
LIB = 'lib/arm64-v8a/libsfaddon_harbour_meecalc.so'
ASSET = 'assets/app.zip'
SHARE = re.compile(
    r'usr/share/(?:applications/harbour-meecalc\.desktop|'
    r'harbour-meecalc/qml/(?:harbour/)?[\w-]+\.(?:qml|svg)|'
    r'harbour-meecalc/translations/harbour-meecalc(?:-[a-z]{2})?\.qm|'
    r'icons/hicolor/(86|108|128|172|256)x\1/apps/harbour-meecalc\.png)')

# Prefer the interpreter's matching zstandard extension over a different Python ABI.
sys.path.append(str(ROOT / 'elf'))


def digest(data):
    return hashlib.sha256(data).hexdigest()


def payload(data):
    if digest(data) != RPM_SHA:
        raise ValueError('RPM SHA-256 mismatch')
    try:
        import rpmfile
    except ImportError as exc:
        raise ValueError('install dependencies: python -m pip install rpmfile zstandard') from exc
    with rpmfile.open(fileobj=io.BytesIO(data)) as rpm:
        h = rpm.headers
        expected = dict(name=b'harbour-meecalc', version=b'1.0.10', release=b'1.3.1.jolla',
                        arch=b'aarch64', os=b'linux', copyright=b'BSD', filedigestalgo=8,
                        sourcerpm=f'harbour-meecalc-{VERSION}.src.rpm'.encode(),
                        distribution=b'sailfishos:chum / 4.5.0.24_aarch64',
                        url=b'https://github.com/monich/harbour-meecalc')
        for key, value in expected.items():
            if h.get(key) != value:
                raise ValueError(f'unexpected RPM {key}')

        # rpmfile skips directories and exposes only permission bits on CPIO members.
        regular = {}
        for i, mode in enumerate(h['filemodes']):
            path = (h['dirnames'][h['dirindexes'][i]] + h['basenames'][i]).decode()
            if stat.S_ISDIR(mode):
                continue
            if not stat.S_ISREG(mode) or h['filelinktos'][i] or path in regular:
                raise ValueError(f'invalid RPM file: {path}')
            regular[path] = i

        files = {}
        try:
            members = rpm.getmembers()
        except rpmfile.NoZSTANDARDModuleError as exc:
            raise ValueError('install for this interpreter: python -m pip install zstandard') from exc
        for member in members:
            name = member.name.removeprefix('./')
            if member.name != './' + name or (name != BIN and not SHARE.fullmatch(name)):
                raise ValueError(f'unexpected RPM path: {member.name}')
            i = regular.pop('/' + name, None)
            if i is None or member.isdir or member.issymlink or member.mode != stat.S_IMODE(h['filemodes'][i]):
                raise ValueError(f'invalid or duplicate RPM member: {name}')
            content = rpm.extractfile(member).read()
            if len(content) != h['filesizes'][i] or digest(content).encode() != h['filemd5s'][i]:
                raise ValueError(f'RPM file mismatch: {name}')
            files[name] = content
        if regular or len(files) != 24:
            raise ValueError('incomplete RPM payload')
    elf = files.pop(BIN)
    if not elf.startswith(b'\x7fELF\x02\x01\x01') or elf[16:20] != b'\x03\x00\xb7\x00':
        raise ValueError('expected AArch64 ELF shared object or PIE')
    return elf, files


def archive(files):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w') as z:
        for name, data in sorted(files.items()):
            entry = zipfile.ZipInfo(name)
            entry.create_system = 0  # Match the original Windows ZIP headers on all hosts.
            z.writestr(entry, data, zipfile.ZIP_DEFLATED)
    return buf.getvalue()


def contents(source):
    with zipfile.ZipFile(source) as z:
        entries = z.infolist()
        if len(entries) != len(set(z.namelist())) or any(e.orig_filename != e.filename for e in entries):
            raise ValueError('duplicate or noncanonical ZIP path')
        return {e.filename: z.read(e) for e in entries}


def write_payload(apk, elf, assets):
    for name, data in ((LIB, elf), (ASSET, assets)):
        entry = zipfile.ZipInfo(name)
        entry.create_system = 0
        apk.writestr(entry, data)


def self_test(data, elf, files, assets):
    damaged = bytearray(data)
    damaged[len(data) // 2] ^= 1
    try:
        payload(damaged)
    except ValueError as exc:
        if str(exc) != 'RPM SHA-256 mismatch':
            raise
    else:
        raise ValueError('corrupt RPM accepted')

    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w') as apk:
        write_payload(apk, elf, assets)
    packed = contents(buf)
    if digest(packed[LIB]) != '7f18911d67a5d23a077df17312e9e460302ee5821514d66e538c133eef0d2d4d':
        raise ValueError('original ELF changed')
    unpacked = contents(io.BytesIO(packed[ASSET]))
    if unpacked != files or packed[ASSET] != archive(unpacked):
        raise ValueError('app.zip round trip changed bytes')
    desktop = configparser.ConfigParser(interpolation=None)
    desktop.optionxform = str
    desktop.read_string(unpacked['usr/share/applications/harbour-meecalc.desktop'].decode())
    if desktop.get('Desktop Entry', 'Exec', fallback=None) != 'harbour-meecalc':
        raise ValueError('unexpected Desktop Exec')
    markers = (b'Copyright (C)', b'Redistributions of source code', b'Redistributions in binary form',
               b'endorse or promote', b'AS IS', b'IN NO EVENT')
    if sum(all(m in text for m in markers) for name, text in unpacked.items() if name.endswith('.qml')) != 7:
        raise ValueError('incomplete BSD-3 notices')
    print('PASS: corrupt RPM rejected; app.zip identical; ELF unchanged; Exec=harbour-meecalc; BSD-3 x7')


def build(sdk, elf, files, assets):
    tools = sdk.resolve() / 'build-tools/36.0.0'
    platform = sdk.resolve() / 'platforms/android-36/android.jar'
    suffix = '.exe' if os.name == 'nt' else ''
    align = tools / ('zipalign' + suffix)
    signer = ('java', '-jar', tools / 'lib/apksigner.jar')
    WORK.mkdir(exist_ok=True)

    def run(*args, **kwargs):
        return subprocess.run(args, cwd=WORK, check=True, **kwargs)

    def certificate(apk):
        result = run(*signer, 'verify', '--print-certs', apk, stdout=subprocess.PIPE)
        hashes = re.findall(rb'Signer #\d+ certificate SHA-256 digest: ([a-fA-F0-9]{64})', result.stdout)
        if len(hashes) != 1:
            raise ValueError(f'expected a single signer: {apk}')
        return hashes[0]

    main_cert = certificate(MAIN)
    manifest = WORK / 'AndroidManifest.xml'
    manifest.write_text(f'''<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="org.sailfishos.addon.meecalc" android:versionCode="1" android:versionName="{VERSION}">
    <application android:label="MeeCalc" android:hasCode="false" android:extractNativeLibs="true" />
</manifest>
''', encoding='utf-8')
    unsigned = WORK / 'unsigned.apk'
    signed = WORK / 'signed.apk'
    run(tools / ('aapt2' + suffix), 'link', '-I', platform, '--manifest', manifest,
        '--min-sdk-version', '30', '--target-sdk-version', '36', '-o', unsigned)
    base = contents(unsigned)
    if set(base) - {'AndroidManifest.xml', 'resources.arsc'} or 'AndroidManifest.xml' not in base:
        raise ValueError('unexpected aapt2 output')
    with zipfile.ZipFile(unsigned, 'a') as apk:
        write_payload(apk, elf, assets)
    run(align, '-f', '16384', unsigned, 'aligned.apk')
    run(*signer, 'sign', '--ks', ROOT / 'debug.jks', '--ks-pass', 'stdin',
        '--min-sdk-version', '30', '--v1-signing-enabled', 'false', '--v4-signing-enabled', 'false',
        '--alignment-preserved', 'true', '--out', signed, 'aligned.apk', input=b'android\n')
    if certificate(signed) != main_cert:
        raise ValueError('signer differs from the desktop APK')
    run(align, '-c', '16384', signed)
    actual = contents(signed)
    if actual != {**base, LIB: elf, ASSET: assets} or contents(io.BytesIO(actual[ASSET])) != files:
        raise ValueError('signed APK differs from original payload')
    if OUTPUT.exists():
        if signed.read_bytes() != OUTPUT.read_bytes():
            raise ValueError('APK digest changed; existing APK kept. Check compression runtime and signer.')
    else:
        signed.replace(OUTPUT)
    print(OUTPUT)
    print('APK SHA-256:', digest(OUTPUT.read_bytes()))
    print(LIB, digest(elf))
    print(ASSET, digest(assets))
    for name in sorted(files):
        if name.endswith(('.desktop', '.png')):
            print(name)


def stage(kit, elf, assets):
    if digest(elf) != '7f18911d67a5d23a077df17312e9e460302ee5821514d66e538c133eef0d2d4d':
        raise ValueError('original ELF changed')
    if digest(assets) != '4ebc8ffd1c377874047d2af5ead31c79ddffe66af2a40e5f166a95b28296b01f':
        raise ValueError('unexpected meecalc.zip digest')
    (kit / 'lib' / 'harbour-meecalc').write_bytes(elf)
    (kit / 'meecalc.zip').write_bytes(assets)
    print(f'Staged MeeCalc into {kit}')


if __name__ == '__main__':
    default = os.getenv('ANDROID_HOME') or os.getenv('ANDROID_SDK_ROOT')
    if not default and os.getenv('LOCALAPPDATA'):
        default = Path(os.environ['LOCALAPPDATA']) / 'Android/Sdk'
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk', type=Path, default=default)
    parser.add_argument('--rpm', type=Path, default=RPM, help='pinned MeeCalc RPM (default: %(default)s)')
    parser.add_argument('--stage', type=Path, help='stage verified MeeCalc ELF and assets into a prepared desktop kit')
    parser.add_argument('--self-test', action='store_true', help='check the payload in memory without SDK or signing')
    args = parser.parse_args()
    if not args.rpm.is_file():
        parser.error(f'RPM not found: {args.rpm}\nDownload {RPM_URL}\n'
                     f'SHA-256: {RPM_SHA}\nPass the downloaded file with --rpm PATH.')
    try:
        data = args.rpm.read_bytes()
        elf, files = payload(data)
        assets = archive(files)
        if args.self_test:
            self_test(data, elf, files, assets)
        elif args.stage:
            stage(args.stage, elf, assets)
        elif args.sdk:
            build(args.sdk, elf, files, assets)
        else:
            parser.error('set ANDROID_HOME or pass --sdk')
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
