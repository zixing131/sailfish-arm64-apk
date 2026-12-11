#!/bin/sh
set -eu
expected_version=$1
. /etc/os-release
[ "$VERSION_ID" = "$expected_version" ]
[ "$(uname -m)" = aarch64 ]
[ "$(readlink /proc/1/exe)" = /usr/lib/systemd/systemd ]
awk '$2 == "/" && $3 == "ext4" { root = 1 }
     $2 == "/sys/fs/cgroup" && $3 == "cgroup2" { cgroup = 1 }
     END { exit !(root && cgroup) }' /proc/mounts
rpmdb --verifydb
printf 'SAILFISH_STAGE2_READY version=%s arch=aarch64 root=ext4 cgroup=v2\n' "$VERSION_ID"
exec systemctl --no-block poweroff
