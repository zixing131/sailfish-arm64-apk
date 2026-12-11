#!/usr/bin/env bash
set -euo pipefail

desktop=0
if [[ ${1:-} == --desktop ]]; then
    desktop=1
    shift
fi
if [[ $# -ne 1 ]]; then
    echo "用法：$0 [--desktop] 新输出目录" >&2
    exit 2
fi
if [[ $(uname -s) != Linux || $(uname -m) != aarch64 || $EUID -ne 0 ]]; then
    echo '制镜需要 ARM64 Linux 环境，以及用于安装 RPM 的 root 权限；安卓端不需要 root。' >&2
    exit 1
fi
for tool in curl python3 rpm rpmdb rpmkeys zypper mkfs.ext4; do
    command -v "$tool" >/dev/null || { echo "缺少 $tool" >&2; exit 1; }
done
sources=$(dirname -- "$(realpath -- "$0")")
release=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["version"])' "$sources/../config/release.json")
if [[ $release != 5.2.0.22 ]]; then
    echo "没有 Sailfish $release 的固定仓库元数据" >&2
    exit 1
fi
base="https://releases.jolla.com/releases/$release/jolla/aarch64"
mkdir -- "$1"
out=$(realpath -- "$1")
root="$out/rootfs"
export LC_ALL=C

curl --fail --silent --show-error --location --max-time 90 \
    "$base/repodata/repomd.xml.key" -o "$out/jolla-release.key"
printf '%s  %s\n' 368d96b110e9a6f77d51d7c7d2a7b170d289bce7dae77b1ad6f718f8070ff18d \
    "$out/jolla-release.key" | sha256sum --check --strict
# Sailfish RPM 4.16 使用 /var/lib/rpm 的 NDB，不能沿用宿主的数据库路径。
install -d "$root/var/lib/rpm"
rpmdb --root "$root" --dbpath /var/lib/rpm --define '_db_backend ndb' --initdb
test -s "$root/var/lib/rpm/Packages.db"
rpmkeys --root "$root" --dbpath /var/lib/rpm --import "$out/jolla-release.key"
zypp=(zypper --root "$root" --non-interactive)
"${zypp[@]}" addrepo --check "$base/" sailfish
"${zypp[@]}" --gpg-auto-import-keys refresh sailfish
printf '%s  %s\n' d0d733df4cf9670818ec75b061ed22c20085dd0b3335008cbae5bd3cf941f090 \
    "$root/var/cache/zypp/raw/sailfish/repodata/repomd.xml" | sha256sum --check --strict

packages=(patterns-sailfish-core gnu-bash systemd dbus zypper)
if (( desktop )); then
    packages+=(patterns-sailfish-ui jolla-sessions-qt5 qt5-plugin-platform-eglfs
        qt5-qtwayland-wayland_egl mesa-llvmpipe-libEGL mesa-llvmpipe-libGLESv2
        mesa-llvmpipe-libgbm mesa-llvmpipe-dri-swrast-driver sailfish-content-ambiences-default
        mce-tools kbd qt5-plugin-generic-evdev)
fi
"${zypp[@]}" --no-refresh install --no-recommends --from sailfish "${packages[@]}"
chroot "$root" /usr/bin/rpmdb --verifydb
chroot "$root" /usr/bin/rpm -qa --qf '%{NAME}\t%{VERSION}-%{RELEASE}\t%{ARCH}\n' \
    | sort > "$out/packages.tsv"
awk -F '\t' '$1 != "gpg-pubkey" && $3 != "aarch64" && $3 != "noarch" { print; bad = 1 } END { exit bad }' \
    "$out/packages.tsv"
test -x "$root/usr/lib/systemd/systemd"

"${zypp[@]}" clean --all
install -d "$root/dev" "$root/etc/systemd/system"
install -D -m 0755 "$sources/stage2-ready.sh" "$root/usr/local/bin/sailfish-stage2-ready"
cat > "$root/etc/systemd/system/sailfish-stage2.service" <<EOF
[Unit]
Description=Sailfish Stage 2 readiness check

[Service]
Type=oneshot
ExecStart=/usr/local/bin/sailfish-stage2-ready $release
StandardOutput=journal+console
EOF

if (( desktop )); then
    bash "$sources/configure-desktop.sh" "$root"
fi

# 直接从目录生成磁盘，避免挂载宿主磁盘或写入物理设备。
mkfs.ext4 -q -d "$root" -L sailfish-root "$out/rootfs.ext4.partial" 4G
mv -- "$out/rootfs.ext4.partial" "$out/rootfs.ext4"
printf '%s\n' "$out/rootfs.ext4"
