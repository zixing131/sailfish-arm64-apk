#!/bin/busybox sh
# Build-only initramfs. The installed desktop boots with its original systemd, not this script.
set -eu
b=/bin/busybox
trap '$b sync; $b poweroff -f' EXIT
$b mount -t devtmpfs devtmpfs /dev
$b mkdir -p /proc /sys
$b mount -t proc proc /proc
$b mount -t sysfs sysfs /sys
$b ln -s /proc/self/fd /dev/fd
$b ln -s /proc/self/fd/0 /dev/stdin
$b ln -s /proc/self/fd/1 /dev/stdout
$b ln -s /proc/self/fd/2 /dev/stderr
for module in /modules/*.ko.gz; do
    case "$module" in *virtio-gpu*|*snd*) continue ;; esac
    $b gzip -dc "$module" > /module.ko
    $b insmod /module.ko
done
for n in 1 2 3 4 5; do
    [ ! -b /dev/vda ] || break
    $b sleep 1
done
$b mount -t ext4 /dev/vda /newroot
$b grep -q '^VERSION_ID=5.2.0.22$' /newroot/etc/sailfish-release
$b ip link set lo up
$b ip link set eth0 up
$b ip addr add 10.0.2.15/24 dev eth0
$b ip route add default via 10.0.2.2
for fs in dev proc sys; do $b mount -o bind /$fs /newroot/$fs; done
$b mount -t tmpfs tmpfs /newroot/run
# Supply DNS only to this build; preserve the disk's original link or absence.
if [ -L /newroot/etc/resolv.conf ] || [ -f /newroot/etc/resolv.conf ]; then
    $b mv /newroot/etc/resolv.conf /newroot/etc/resolv.conf.sfos-build
fi
echo 'nameserver 10.0.2.3' > /newroot/etc/resolv.conf
$b mkdir -p /newroot/dev/pts
$b mount -t devpts devpts /newroot/dev/pts
$b cat > /newroot/run/install-apps <<'PACKAGES'
export PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/root LC_ALL=C GNUPGHOME=/run/gnupg GPG_TTY=/dev/ttyAMA0
mkdir -m 0700 -p "$GNUPGHOME"
curl -fsSL --max-time 90 https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/repodata/repomd.xml.key -o /run/release.key
printf '%s  %s\n' 368d96b110e9a6f77d51d7c7d2a7b170d289bce7dae77b1ad6f718f8070ff18d /run/release.key | sha256sum -c -
rpmkeys --import /run/release.key
gpg2 --batch --import /run/release.key
rpm -q gpg-pubkey
# Installing ssu-vendor-data rewrites /etc/zypp/repos.d and evicts its cache mid-transaction.
mkdir -p /run/repos /run/raw /run/solv /run/packages
zypp=(zypper --non-interactive --reposd-dir /run/repos --raw-cache-dir /run/raw --solv-cache-dir /run/solv --pkg-cache-dir /run/packages)
"${zypp[@]}" addrepo --check https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/ sailfish
"${zypp[@]}" addrepo --check https://releases.jolla.com/jolla-apps/5.2.0.22/aarch64/ sfos-apps
"${zypp[@]}" refresh sailfish sfos-apps
cd /run/raw
printf '%s  %s\n' d0d733df4cf9670818ec75b061ed22c20085dd0b3335008cbae5bd3cf941f090 sailfish/repodata/repomd.xml \
    07a2ae03b7ec9425dc12545f15a21d0056abf2e35a659f861a620e5d0e613501 sfos-apps/repodata/repomd.xml | sha256sum -c -
cd /
"${zypp[@]}" --no-refresh install --no-recommends --download-in-advance --repo sailfish --repo sfos-apps \
    patterns-sailfish-applications patterns-sailfish-store-applications jolla-keyboard-layout-all
rpmdb --verifydb
rpm -q patterns-sailfish-applications patterns-sailfish-store-applications jolla-settings jolla-clock jolla-calculator jolla-notes sailfish-browser
PACKAGES
# libzypp's GPGME needs a controlling terminal to verify repository signatures.
$b setsid -c $b chroot /newroot /bin/bash -eu /run/install-apps </dev/ttyAMA0 >/dev/ttyAMA0 2>&1
$b umount /newroot/dev/pts
$b rm /newroot/etc/resolv.conf
if [ -L /newroot/etc/resolv.conf.sfos-build ] || [ -f /newroot/etc/resolv.conf.sfos-build ]; then
    $b mv /newroot/etc/resolv.conf.sfos-build /newroot/etc/resolv.conf
fi
for fs in run sys proc dev; do $b umount /newroot/$fs; done
$b umount /newroot
echo SAILFISH_APPLICATIONS_INSTALLED
