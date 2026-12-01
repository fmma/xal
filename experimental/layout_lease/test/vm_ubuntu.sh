#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
#
# Runs layout_lease_test on a kernel that Ubuntu ships, in QEMU inside a container:
#
#   test/vm_ubuntu.sh [<kernel version>]    # default 6.8.0-117-generic, of Ubuntu 24.04
#
# Ubuntu builds its kernels with CONFIG_EXPORTFS_BLOCK_OPS, so XFS breaks the lease at a write
# there. Needs docker and /dev/kvm. UBUNTU_MIRROR names another mirror of the package archive, as
# http://dk.archive.ubuntu.com/ubuntu/.
set -e

KVER=${1:-6.8.0-117-generic}
HERE=$(cd "$(dirname "$0")/.." && pwd)

docker run --rm -i --device /dev/kvm -v "$HERE:/src:ro" -e KVER="$KVER" -e UBUNTU_MIRROR \
	ubuntu:24.04 bash -s <<'EOF'
set -e
export DEBIAN_FRONTEND=noninteractive
if [ -n "$UBUNTU_MIRROR" ]; then
	sed -i "s|http://[a-z.]*ubuntu.com/ubuntu/|$UBUNTU_MIRROR|" /etc/apt/sources.list.d/ubuntu.sources
fi
apt-get update -qq
apt-get install -y -qq --no-install-recommends "linux-image-$KVER" "linux-headers-$KVER" \
	gcc-13 libc6-dev make kmod busybox-static xfsprogs cpio zstd qemu-system-x86 > /dev/null
depmod "$KVER"

cp -r /src /build
cd /build
make -C module KDIR="/usr/src/linux-headers-$KVER" CC=gcc-13
gcc-13 -O2 -static -Wall -Wextra -Werror -Imodule -o layout_lease_test test/layout_lease_test.c

R=/initrd
mkdir -p $R/bin $R/dev $R/proc $R/sys $R/mnt $R/lib/modules
cp /bin/busybox $R/bin/
for applet in sh mount insmod rmmod dmesg grep poweroff mkdir; do
	ln -s busybox $R/bin/$applet
done
# mkfs.xfs with the libraries it loads
for f in /usr/sbin/mkfs.xfs $(ldd /usr/sbin/mkfs.xfs | grep -o '/[^ ]*'); do
	install -D "$f" "$R$f"
done
# xfs.ko and what it depends on, in load order, unpacked for the insmod of busybox
n=0
for ko in $(modprobe -S "$KVER" --show-depends xfs | awk '/^insmod/ { print $2 }'); do
	n=$((n + 1))
	zstd -q -d "$ko" -o "$R/lib/modules/$(printf '%02d' $n)-$(basename "${ko%.zst}")"
done
cp module/layout_lease.ko layout_lease_test $R/

cat > $R/init <<'INIT'
#!/bin/sh
export PATH=/bin:/usr/sbin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
mkdir -p /dev/shm
mount -t tmpfs tmpfs /dev/shm
for ko in /lib/modules/*.ko; do
	insmod "$ko"
done
insmod /layout_lease.ko
mkfs.xfs -q /dev/vda
mount -t xfs /dev/vda /mnt
# So that the timeout case runs, and takes two seconds
echo 2 > /proc/sys/fs/lease-break-time
/layout_lease_test /mnt
echo "TEST rc=$?"
rmmod layout_lease
echo "RMMOD rc=$?"
dmesg | grep -E 'BUG:|Oops:|WARNING: CPU|locks_delete_lock|layout_lease: release failed'
echo "DMESG rc=$?"
poweroff -f
INIT
chmod +x $R/init
(cd $R && find . | cpio -o -H newc 2> /dev/null | gzip -1) > /initrd.img

truncate -s 1G /disk.img
qemu-system-x86_64 -enable-kvm -cpu host -m 2G -smp 4 -nographic -no-reboot \
	-kernel "/boot/vmlinuz-$KVER" -initrd /initrd.img -append "console=ttyS0 quiet panic=-1" \
	-drive file=/disk.img,if=virtio,format=raw < /dev/null | tee /qemu.log

grep -q '^TEST rc=0' /qemu.log
grep -q '^RMMOD rc=0' /qemu.log
grep -q '^DMESG rc=1' /qemu.log
EOF
