#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# new-image.sh: what survives the installation of a new image, for both installers (lisbon-super einspielen,
# enchilada-einspielen). The scripts themselves on simulated systems in a container: no phone, no root, some seconds.
# Checked are PINs, wallet and application keys above all (/var/lib/keyhold, /etc/keyhold, /var/lib/lisbon-fpc): content,
# rights, owner; and that a full disk never costs the old system.
#   test/new-image.sh [IMAGE]     IMAGE: a container image with a shell, default debian:testing
set -eu
if [ "${1:-}" != inside ]; then
	here=$(cd "$(dirname "$0")/.." && pwd)
	exec docker run --rm --network none --cap-add SYS_ADMIN --security-opt apparmor=unconfined \
		-v "$here:/r:ro" -v "$(command -v busybox):/busybox:ro" "${1:-debian:testing}" sh /r/test/new-image.sh inside
fi

W=/work; M=/mnt/super; failed=0
mkdir -p $W/bin $W/bb $W/block/sim $M
for a in $(/busybox --list); do ln -s /busybox $W/bb/$a; done
# the device below the scripts; everything that handles files is the busybox of the installers
cat > $W/bin/lisbon-lpdm <<'X'
#!/bin/sh
case "$1 ${2:-}" in
	"hinter-userdata pruefen") ;;
	"hinter-userdata abbilden")
		if [ "${3:-}" = --ro ]; then echo 1; else echo 0; fi > /work/block/sim/ro
		echo "device sim 0:0" ;;
esac
exit 0
X
printf '#!/bin/sh\necho "$1: LABEL=\\"lisbon-root\\" TYPE=\\"ext4\\""\n' > $W/bin/blkid
for p in mount umount e2fsck insmod; do printf '#!/bin/sh\n' > $W/bin/$p; done
chmod 755 $W/bin/*
# lisbon-super looks at the write protection of all block devices: here there is one, not those of this machine
sed 's#/sys/class/block/#/work/block/#g' /r/devices/lisbon/initramfs/lisbon-super > $W/lisbon-super

check() { if "$@"; then :; else failed=$((failed + 1)); echo "FAILED ($name): $*"; fi; }
tree() { (cd "$1" && find . -printf '%p %y %m %U:%G\n' | LC_ALL=C sort; cd "$1" && find . -type f -exec sha256sum {} + | LC_ALL=C sort); }
disk() { umount $M 2>/dev/null || true; mount -t tmpfs -o size=$1 t $M; }

# old <folder> <MiB in the store>
old() {
	mkdir -p "$1/usr/lib/systemd" "$1/etc/ssh" "$1/etc/keyhold/conf.d" "$1/home/user" "$1/root" "$1/var/lib/keyhold/accounts" \
		"$1/var/lib/lisbon-fpc/data/vendor"
	echo old > "$1/etc/lisbon-rootfs"; echo old > "$1/etc/os-release"; echo old > "$1/usr/lib/systemd/systemd"
	echo "user:old:1::::::" > "$1/etc/shadow"
	echo wallet > "$1/home/user/wallet"; chown -R 1000:1000 "$1/home/user"
	echo "Backend=android-tee" > "$1/etc/keyhold/conf.d/90-admin.conf"
	echo '{"format": 1}' > "$1/var/lib/keyhold/1000.json"; echo previous > "$1/var/lib/keyhold/1000.previous.json"
	head -c "$2" /dev/urandom > "$1/var/lib/keyhold/1000.1798000000.json"
	: > "$1/var/lib/keyhold/accounts/1000"
	chmod 600 "$1"/var/lib/keyhold/*.json; chmod 711 "$1/var/lib/keyhold"; chmod 755 "$1/var/lib/keyhold/accounts"
	echo attempts > "$1/var/lib/lisbon-fpc/data/vendor/store"; chown -R 1234:1235 "$1/var/lib/lisbon-fpc/data"
	chmod 700 "$1/var/lib/lisbon-fpc"
}
# new <name> <MiB>: the archive of an image
new() {
	mkdir -p $W/$1/usr/lib/systemd $W/$1/etc/ssh $W/$1/home/user $W/$1/root $W/$1/var/lib
	echo new > $W/$1/etc/lisbon-rootfs; echo new > $W/$1/etc/os-release; echo new > $W/$1/usr/lib/systemd/systemd
	echo "user:new:1::::::" > $W/$1/etc/shadow
	head -c "$2" /dev/urandom > $W/$1/usr/bulk
	if [ $1 = with ]; then
		mkdir -p $W/$1/var/lib/keyhold $W/$1/etc/keyhold/conf.d
		echo image > $W/$1/etc/keyhold/conf.d/10-image.conf
	fi
	tar -C $W/$1 -czf $W/$1.tar.gz .
}
# not the shell of busybox: that one never looks for mount and insmod in PATH
lisbon() { PATH=$W/bin:$W/bb /bin/sh $W/lisbon-super einspielen "$1" > $W/log 2>&1; }
enchilada() { PATH=$W/bb sh /r/devices/enchilada/installer/enchilada-einspielen $M < "$1" > $W/log 2>&1; }
# kept <old copy> <new root>
kept() {
	for p in var/lib/keyhold home/user $3; do
		tree "$1/$p" > $W/a; tree "$2/$p" > $W/b
		check cmp $W/a $W/b
	done
	check cmp "$1/etc/keyhold/conf.d/90-admin.conf" "$2/etc/keyhold/conf.d/90-admin.conf"
	check grep -q new "$2/etc/shadow"
	check grep -q new "$2/etc/lisbon-rootfs"
	[ $image = without ] || check test -f "$2/etc/keyhold/conf.d/10-image.conf"
}

new without 1000000; new with 1000000; new big 12000000
old $W/old 100000; old $W/full 8000000
for image in without with; do
	name="lisbon, image $image keyhold"
	disk 64m; cp -a $W/old $M/mobian
	check lisbon $W/$image.tar.gz
	kept $W/old $M/mobian var/lib/lisbon-fpc
	check test "$(ls $M)" = mobian
	name="enchilada, image $image keyhold"
	disk 64m; cp -a $W/old/. $M/
	check enchilada $W/$image.tar.gz
	kept $W/old $M ""
	check test ! -e $M/tuxling-neu
done
image=without

name="lisbon, disk full before anything is deleted"
disk 13m; cp -a $W/full $M/mobian; tree $M > $W/before
check eval '! lisbon $W/without.tar.gz'
check grep -q "cannot copy /var/lib/keyhold.*old system unchanged" $W/log
tree $M > $W/after; check cmp $W/before $W/after

name="lisbon, disk full after the old system is gone"
disk 24m; cp -a $W/full $M/mobian
check eval '! lisbon $W/big.tar.gz'
check grep -q "cannot copy /var/lib/keyhold into the new system.*repeat" $W/log
tree $W/full/var/lib/keyhold > $W/a; tree $M/lisbon-erhalt/var/lib/keyhold > $W/b; check cmp $W/a $W/b
check test -f $M/lisbon-erhalt/home/user/wallet
mount -o remount,size=64m $M
check lisbon $W/big.tar.gz
kept $W/full $M/mobian var/lib/lisbon-fpc
check test "$(ls $M)" = mobian

name="enchilada, disk full"
disk 24m; cp -a $W/full/. $M/; tree $M > $W/before
check eval '! enchilada $W/big.tar.gz'
check grep -q "cannot copy /var/lib/keyhold.*old system unchanged" $W/log
tree $M > $W/after; check cmp $W/before $W/after

name="broken archive"
head -c 500000 $W/without.tar.gz > $W/half.tar.gz
disk 64m; cp -a $W/old/. $M/; tree $M > $W/before
check eval '! enchilada $W/half.tar.gz'
tree $M > $W/after; check cmp $W/before $W/after
disk 64m; cp -a $W/old $M/mobian
check eval '! lisbon $W/half.tar.gz'
check lisbon $W/without.tar.gz
kept $W/old $M/mobian var/lib/lisbon-fpc

name="no old system"
disk 64m; check lisbon $W/with.tar.gz; check test ! -e $M/mobian/var/lib/keyhold/1000.json
disk 64m; check enchilada $W/with.tar.gz; check test ! -e $M/var/lib/keyhold/1000.json
echo "$failed failed"
[ $failed = 0 ]
