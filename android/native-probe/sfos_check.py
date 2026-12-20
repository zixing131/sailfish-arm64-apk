"""Run with the image's ARM64 Python, not Android's runtime."""
import os
import sys
import time

uid, libdir = sys.argv[1:]
assert os.getuid() == int(uid) >= 10000 and os.uname().machine == 'aarch64'
assert os.readlink('/proc/self/exe') == libdir + '/libsf_ld-linux-aarch64.so.1.so'
print('uid=%s arch=aarch64 page=%d Python=%s' % (uid, os.sysconf('SC_PAGESIZE'), sys.version.split()[0]))

import ctypes
import socket
import threading
import zlib

tx, rx = socket.socketpair()
with tx, rx:
    rx.settimeout(2)
    worker = threading.Thread(target=tx.sendall, args=(b'Sailfish',))
    worker.start()
    with rx.makefile('rb') as stream, open('test', 'wb') as f:
        f.write(stream.read(8))
    worker.join(2)
    with open('test', 'rb') as f:
        assert not worker.is_alive() and f.read() == b'Sailfish'
print('thread + Unix socket + file: OK')

start = time.monotonic_ns()
qml = ctypes.CDLL('libQt5Qml.so.5')
qml.qVersion.restype = ctypes.c_char_p
version = qml.qVersion().decode()
assert version == '5.6.3'
print('Qt=%s Qml_dlopen_ms=%.2f' % (version, (time.monotonic_ns() - start) / 1e6))
with open('/proc/self/maps') as maps:
    loaded = maps.read()
for name in ('ld-linux-aarch64.so.1', 'libc.so.6', 'python3.11', 'libQt5Core.so.5', 'libQt5Qml.so.5'):
    assert libdir + '/libsf_' + name + '.so\n' in loaded, name
    print('mapped:', name)
assert 'qemu' not in loaded.lower()

raw = bytes(range(256)) * 16384
packed = zlib.compress(raw)
start = time.monotonic_ns()
for _ in range(8):
    data = zlib.decompress(packed)
    assert data == raw
print('inflate+verify 32 MiB: %.2f ms crc32=%08x' % ((time.monotonic_ns() - start) / 1e6, zlib.crc32(data)))
print('SFOS_NATIVE_OK')
