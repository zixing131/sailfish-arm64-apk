#!/usr/bin/env python3
"""检查固定版本的 AArch64 软件包，不验证根文件系统完整性或可启动性。"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import gzip
import hashlib
import json
from pathlib import Path
from urllib.request import urlopen
import xml.etree.ElementTree as ET

PRIMARY = {
    '5.2.0.22': '1e21dcf68cd4b98fe2555ecc5509b957a1446ba3a1565c8edf01ebbcd0f37ee4',
}
PACKAGES = {'systemd', 'lipstick-qt5', 'lipstick-jolla-home-qt5', 'qt5-qtcore',
            'qt5-qtwayland-wayland_egl', 'jolla-settings'}
NS = {'rpm': 'http://linux.duke.edu/metadata/common'}


def fetch(url, sha256):
    with urlopen(url, timeout=60) as response:
        data = response.read()
    if hashlib.sha256(data).hexdigest() != sha256:
        raise ValueError(f'SHA-256 mismatch: {url}')
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--index-only', action='store_true', help='Skip downloading the RPMs')
    args = parser.parse_args()
    release = json.loads((Path(__file__).resolve().parents[1] / 'config/release.json').read_text())['version']
    if release not in PRIMARY:
        parser.error(f'no pinned repository index for Sailfish {release}')
    base = f'https://releases.jolla.com/releases/{release}/jolla/aarch64/'
    sha256 = PRIMARY[release]
    metadata = ET.fromstring(gzip.decompress(fetch(f'{base}repodata/{sha256}-primary.xml.gz', sha256)))
    packages = {}
    for rpm in metadata.findall('rpm:package', NS):
        name = rpm.findtext('rpm:name', namespaces=NS)
        if name not in PACKAGES or rpm.findtext('rpm:arch', namespaces=NS) != 'aarch64':
            continue
        digest = rpm.find('rpm:checksum', NS)
        if name in packages or digest.get('type') != 'sha256':
            raise ValueError(f'ambiguous package or unexpected digest: {name}')
        url = base + rpm.find('rpm:location', NS).get('href')
        packages[name] = (url, digest.text)
    if missing := PACKAGES - packages.keys():
        raise ValueError(f'missing AArch64 RPMs: {", ".join(sorted(missing))}')

    def verify(item):
        url, digest = item
        if not args.index_only and not fetch(url, digest).startswith(b'\xed\xab\xee\xdb'):
            raise ValueError(f'not an RPM: {url}')
        return {'url': url, 'sha256': digest}

    with ThreadPoolExecutor(max_workers=4) as pool:
        names = sorted(packages)
        manifest = dict(zip(names, pool.map(verify, (packages[name] for name in names))))
    print(json.dumps({'version': release, 'arch': 'aarch64', 'rpms_verified': not args.index_only,
                      'packages': manifest}, indent=2))


if __name__ == '__main__':
    main()
