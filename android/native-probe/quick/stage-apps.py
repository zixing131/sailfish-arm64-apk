"""Stage fixed Vince applications for local offline inspection only, not distribution."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import sys
import tarfile
import zipfile

sys.dont_write_bytecode = True
ANDROID = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ANDROID), str(ANDROID / '.probe-build/elf')]
from elftools.elf.elffile import ELFFile
from native_payload import ROOTFS, VINCE_SHA256

APPS = ('store-client', 'voicecall-ui', 'jolla-messages', 'sailfish-browser', 'ofonod', 'fingerterm')
PROGRAMS = {f'usr/{directory}/{app}': app for directory in ('bin', 'sbin', 'libexec') for app in APPS}
PROGRAMS['usr/libexec/ofono/ofonod'] = 'ofonod'
UI_APPS = set(APPS) - {'ofonod'}
DATA = {app: f'usr/share/{app}/' for app in UI_APPS}
DATA['voicecall-ui'] = 'usr/share/voicecall-ui-jolla/'
VOICECALL = re.compile(r'usr/(?:s?bin|libexec(?:/[^/]+)*)/voicecall-manager|'
                       r'usr/lib64/(?=[^\n]*voicecall)(?:.*/|[^/]*plugin)[^/]*\.so(?:\.\d+)*', re.I)
SHELL = re.compile(rb'(?:^|[\s/"\'])(?:[bdkz]?ash|[bkzc]?sh|busybox|fish)(?=[\s"\']|$)')
LIBRARY = re.compile(r'(?:lib64/|usr/lib64/(?:pulseaudio/|xulrunner-qt5-115\.40\.0/)?)'
                     r'([^/]+\.so(?:\.[^/]+)?)')
SYSTEM = re.compile(r'^(?:ld[.-]|linker(?:64)?$|lib(?:c|m|mvec|pthread|dl|rt|resolv|anl|util|'
                    r'BrokenLocale|thread_db|nss_\w+|nsl|crypt|memusage|pcprofile|c_malloc_debug|'
                    r'SegFault|cidn)(?:\.so(?:\.|$)|-\d))')


def safe_path(path):
    for part in path.split('/'):
        if (not part or part.endswith(('.', ' ')) or '\\' in part or ':' in part or '\0' in part
                or (os.name == 'nt' and os.path.isreserved(part))):
            raise ValueError(f'invalid archive path: {path!r}')
    return path


def launcher(path, data):
    name = path.rsplit('/', 1)[1][:-8]
    if name in UI_APPS:
        return name
    # The launcher ID can differ from the program name. Inspect Exec without invoking it.
    for line in data.decode('utf-8', 'replace').splitlines():
        if line.startswith('Exec='):
            for word in line[5:].split():
                app = PROGRAMS.get(word.lstrip('/'), word)
                if app in UI_APPS:
                    return app


def scan(archive, kit):
    providers, programs, resources, desktop, voicecall = {}, {}, {}, {}, {}
    data_dirs = tuple(DATA.values())
    for member in archive:
        if member.type not in (tarfile.REGTYPE, tarfile.AREGTYPE) or member.sparse is not None:
            continue
        path = member.name.removeprefix('./')
        entry = re.fullmatch(r'usr/share/applications/[^/]+\.desktop', path)
        if entry or path.startswith(data_dirs):
            safe_path(path)
            data = archive.extractfile(member).read()
            if data.startswith((b'\x7fELF', b'#!')) or path.lower().endswith(('.sh', '.bash', '.zsh', '.ksh')):
                continue
            if entry:
                if any(SHELL.search(line[5:]) for line in data.splitlines() if line.startswith(b'Exec=')):
                    continue
                app = launcher(path, data)
                if not app:
                    continue
                desktop[path] = app
            resources[path] = data
            continue
        app = PROGRAMS.get(path)
        inspect_only = VOICECALL.fullmatch(path)
        if not app and not inspect_only:
            match = LIBRARY.fullmatch(path)
            if not match or SYSTEM.match(match[1]):
                continue
        data = archive.extractfile(member).read()
        if inspect_only:
            voicecall[path] = {'arm64_elf': False}
        if data[:6] != b'\x7fELF\x02\x01':
            continue
        elf = ELFFile(io.BytesIO(data))
        if elf.header.e_machine != 'EM_AARCH64' or elf.header.e_type not in ('ET_EXEC', 'ET_DYN'):
            continue
        dynamic = next(elf.iter_segments(type='PT_DYNAMIC'), None)
        deps = {tag.needed for tag in dynamic.iter_tags('DT_NEEDED')} if dynamic else set()
        if inspect_only:
            voicecall[path] = {'arm64_elf': True, 'needed': sorted(deps)}
            continue
        if app:
            name = app
            programs[name] = path
        else:
            if not dynamic or elf.header.e_type != 'ET_DYN':
                continue
            name = next((tag.soname for tag in dynamic.iter_tags('DT_SONAME')), match[1])
            if name in kit or SYSTEM.match(name):
                continue
            if not re.fullmatch(r'[a-zA-Z0-9_+.-]+\.so(?:\.[a-zA-Z0-9_+.-]+)?', name):
                raise ValueError(f'invalid SONAME: {name!r}')
            safe_path(name)
        providers[name] = data, deps
    return providers, programs, resources, desktop, voicecall


def closure(providers, programs, kit):
    selected, missing, excluded = set(), set(), set()
    pending = set(programs)
    while pending:
        name = pending.pop()
        if SYSTEM.match(name):
            excluded.add(name)
        elif name not in providers:
            missing.add(name)
        else:
            selected.add(name)
            pending.update(providers[name][1] - selected - kit)
    assert all(providers[n][1] <= selected | kit | missing | excluded for n in selected)
    return selected, missing, excluded


def self_test():
    system = {'libc.so.6', 'libm.so.6', 'libpthread.so.0', 'ld-linux-aarch64.so.1'}
    providers = {'app': (b'', {'a', 'kit'}), 'a': (b'', {'b'}), 'b': (b'', {'a', 'missing'} | system)}
    providers.update({name: (b'', set()) for name in system | {'kit', 'unused'}})
    if closure(providers, {'app'}, {'kit'}) != ({'app', 'a', 'b'}, {'missing'}, system):
        raise AssertionError('dependency closure or system exclusion')
    safe_path(DATA['voicecall-ui'] + 'main.qml')
    for path in ('../x', '/x', 'a/../x', 'a\\x', 'C:/x', 'a//x', 'a/.. ', 'a\0x'):
        try:
            safe_path(path)
        except ValueError:
            continue
        raise AssertionError(path)
    print('stage-apps self-test passed')


def main():
    if sys.argv[1:] == ['--self-test']:
        return self_test()
    parser = argparse.ArgumentParser(description=__doc__, epilog='Run standalone checks with --self-test.')
    parser.add_argument('vince', type=Path)
    parser.add_argument('kit', type=Path)
    parser.add_argument('new_output', type=Path)
    args = parser.parse_args()
    out = args.new_output
    if os.path.lexists(out):
        parser.error('output must be a new directory')
    kit = {p.name for p in (args.kit / 'lib').iterdir() if p.is_file()}
    with args.vince.open('rb') as source:
        if hashlib.file_digest(source, 'sha256').hexdigest() != VINCE_SHA256:
            parser.error('Vince SHA-256 mismatch')
        source.seek(0)
        with zipfile.ZipFile(source) as image, image.open(ROOTFS) as stream, \
                tarfile.open(fileobj=stream, mode='r|bz2', bufsize=1 << 20) as archive:
            providers, programs, resources, desktop, voicecall = scan(archive, kit)
    selected, missing, excluded = closure(providers, programs, kit)
    counts = {app: sum(path.startswith(prefix) for path in resources) for app, prefix in DATA.items()}
    report = dict(sha256=VINCE_SHA256, programs=programs, desktop=desktop, data_files=counts,
                  libraries=sorted(selected - programs.keys()), excluded_system=sorted(excluded),
                  missing_programs=sorted(set(APPS) - programs.keys()), missing_needed=sorted(missing),
                  missing_desktop=sorted(UI_APPS - set(desktop.values())),
                  missing_data=sorted(app for app in counts if not counts[app]),
                  voicecall_inspection_only=voicecall)
    out.mkdir()
    (out / 'lib').mkdir()
    for name in selected:
        with (out / 'lib' / name).open('xb') as target:
            target.write(providers[name][0])
    for path, data in resources.items():
        dest = out / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        with dest.open('xb') as target:
            target.write(data)
    summary = json.dumps(report, indent=2, sort_keys=True)
    with (out / 'report.json').open('x', encoding='utf-8') as target:
        print(summary, file=target)
    print(summary)


if __name__ == '__main__':
    main()
