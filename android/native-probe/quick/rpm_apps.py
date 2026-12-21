"""Read only file ownership and package identity from the pinned RPM NDB."""
import hashlib
import re
import stat
import struct
import zlib

DB = 'var/lib/rpm/Packages.db'
# RPM tag -> header type. No script or payload tags are consumed.
TYPES = {1000: 6, 1001: 6, 1002: 6, 1003: 4, 1022: 6, 5011: 4,
         1029: 1, 1030: 3, 1035: 8, 1116: 4, 1117: 8, 1118: 8}


def headers(db):
    if len(db) < 4096 or db[:8] != b'RpmP\0\0\0\0':
        raise ValueError('invalid RPM NDB')
    end = struct.unpack_from('<I', db, 12)[0] * 4096
    if not 4096 <= end <= len(db):
        raise ValueError('invalid NDB slot table')
    seen = set()
    for marker, key, block, blocks in struct.iter_unpack('<4sIII', db[32:end]):
        if marker != b'Slot' or key in seen:
            raise ValueError('invalid or duplicate NDB slot')
        if not (key or block or blocks):
            continue
        seen.add(key)
        start, stop = block * 16, (block + blocks) * 16
        if not key or blocks < 3 or not end <= start < stop <= len(db):
            raise ValueError('invalid NDB bounds')
        blob = db[start:stop]
        magic, owner, _, length = struct.unpack_from('<4sIII', blob)
        if (magic != b'BlbS' or owner != key or not 0 <= len(blob) - length - 28 < 16
                or struct.unpack_from('<II4s', blob, -12) != (zlib.adler32(blob[:-12]), length, b'BlbE')):
            raise ValueError('corrupt NDB record')
        # NDB slots are little endian; embedded RPM headers are big endian.
        count, size = struct.unpack_from('>II', blob, 16)
        if length != 8 + count * 16 + size:
            raise ValueError('invalid RPM header size')
        data = blob[24 + count * 16:16 + length]
        tags = {}
        for tag, kind, offset, n in struct.iter_unpack('>IIII', blob[24:24 + count * 16]):
            if tag not in TYPES:
                continue
            if tag in tags or kind != TYPES[tag] or not n or (tag in (1000, 1001, 1002, 1003, 1022, 5011) and n != 1):
                raise ValueError(f'invalid RPM tag {tag}')
            if kind in (6, 8):
                values = data[offset:].split(b'\0', n)
                if len(values) != n + 1:
                    raise ValueError('truncated RPM strings')
                tags[tag] = values[:-1]
            else:
                code = {1: 'B', 3: 'H', 4: 'I'}[kind]
                if offset + n * struct.calcsize('>' + code) > size:
                    raise ValueError('truncated RPM integers')
                tags[tag] = struct.unpack_from(f'>{n}{code}', data, offset)
        yield tags


def paths(app):
    return 'usr/bin/' + app, 'usr/share/applications/' + app + '.desktop'


def applications(apps, files, records):
    wanted = {('/' + p).encode('ascii'): p for app in apps for p in paths(app)}
    if not apps or len(wanted) != 2 * len(apps) or set(wanted.values()) - files.keys():
        raise ValueError('missing or duplicate application input')
    owners = {}
    for rpm in records:
        dirs = rpm.get(1118, ())
        for i, (base, index) in enumerate(zip(rpm.get(1117, ()), rpm.get(1116, ()), strict=True)):
            if index >= len(dirs):
                raise ValueError('invalid RPM directory index')
            path = wanted.get(dirs[index] + base)
            if not path:
                continue
            if (path in owners or any(len(rpm.get(t, ())) != len(rpm[1117]) for t in (1029, 1030, 1035))
                    or rpm[1029][i] != 0 or not stat.S_ISREG(rpm[1030][i]) or rpm.get(5011) != (8,)
                    or hashlib.sha256(files[path]).hexdigest().encode() != rpm[1035][i]):
                raise ValueError(f'invalid RPM owner or digest: {path}')
            owners[path] = rpm
    rows = []
    for app in apps:
        binary, desktop = paths(app)
        rpm = owners.get(binary)
        if not rpm or rpm is not owners.get(desktop) or rpm.get(1022) != [b'aarch64']:
            raise ValueError(f'missing or inconsistent RPM ownership: {app}')
        name, version, release = (rpm.get(tag, [b''])[0] for tag in (1000, 1001, 1002))
        if not all(re.fullmatch(rb'[A-Za-z0-9][A-Za-z0-9._+~^-]*', s) for s in (app.encode('ascii'), name, version, release)):
            raise ValueError(f'invalid RPM identity: {app}')
        epoch = rpm.get(1003, (0,))[0]
        evr = (b'%d:' % epoch if epoch else b'') + version + b'-' + release
        rows.append(b'%s\t%s\t%s\taarch64\n' % (app.encode('ascii'), name, evr))
    return b''.join(rows)


if __name__ == '__main__':
    files = dict.fromkeys(paths('demo'), b'test')
    rpm = {1000: [b'pkg'], 1001: [b'1'], 1002: [b'2'], 1003: (3,), 1022: [b'aarch64'], 5011: (8,),
           1117: [b'demo', b'demo.desktop'], 1118: [b'/usr/bin/', b'/usr/share/applications/'], 1116: (0, 1),
           1029: (0, 0), 1030: (0o100755, 0o100644), 1035: [hashlib.sha256(b'test').hexdigest().encode()] * 2}
    assert applications(['demo'], files, [rpm]) == b'demo\tpkg\t3:1-2\taarch64\n'
    for records in ([], [rpm, rpm], [rpm | {1035: [b'', b'']}], [rpm | {1000: [b'bad\tname']}]):
        try:
            applications(['demo'], files, records)
        except ValueError:
            continue
        raise AssertionError('accepted invalid ownership')
    print('RPM application self-test passed')
