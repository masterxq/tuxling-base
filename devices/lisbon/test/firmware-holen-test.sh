#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# firmware-holen with the real lists against partitions made here. No phone, no root; needs e2fsprogs.
set -u
PATH=$PATH:/usr/sbin:/sbin
H=$(cd "$(dirname "$0")/.." && pwd)
W=$(mktemp -d) || exit 1
trap 'rm -rf "$W"' EXIT
R=$W/root U=$W/root/usr/lib/firmware/updates bad=0
mkdir -p "$R/usr/lib/lisbon/firmware" "$W/dev" "$W/tmp"
cp "$H"/files/usr/lib/lisbon/firmware/*.liste "$R/usr/lib/lisbon/firmware/"
run() { LISBON_ROOT=$R LISBON_BLOCK=$W/block LISBON_DEV=$W/dev TMPDIR=$W/tmp sh "$H/files/usr/lib/lisbon/firmware-holen" "$@" > "$W/log" 2>&1; }
check() { if [ "$2" = 1 ]; then echo "  ok      $1"; else echo "  FAILED  $1"; cat "$W/log"; bad=1; fi; }

# every file of the lists, 3000 random bytes; image <partition> [<path to leave out>]
image() {
	rm -rf "$W/tree" "$W/dev/$1"
	mkdir -p "$W/tree" "$W/block/$1"
	cat "$R"/usr/lib/lisbon/firmware/*.liste | sed 's/#.*//' | while read -r q p _; do
		[ "${q#-}" = "$1" ] && [ "$p" != "${2:-}" ] || continue
		mkdir -p "$W/tree/${p%/*}" "$W/orig/$1${p%/*}"
		head -c 3000 /dev/urandom > "$W/tree/$p"
		cp "$W/tree/$p" "$W/orig/$1$p"
	done
	mke2fs -q -t ext4 -d "$W/tree" "$W/dev/$1" 8M
	printf 'DEVNAME=%s\nPARTNAME=%s\n' "$1" "$1" > "$W/block/$1/uevent"
}
for p in nvdata nvcfg persist; do image $p; done
cali=/factory/audio/aw_cali.bin
sums=$(cat "$W"/dev/* | sha256sum)

run; check "everything is there" "$([ $? = 0 ] && echo 1)"
check "calibration of the speaker whole, WLAN cut" \
	"$(cmp "$W/orig/persist$cali" "$U/aw_cali.bin" && [ "$(stat -c %s "$U/mediatek/lisbon/WIFI_NVRAM")" = 2048 ] && echo 1)"
check "the partitions are as before" "$([ "$sums" = "$(cat "$W"/dev/* | sha256sum)" ] && echo 1)"
run; check "again: nothing to do, nothing said" "$([ $? = 0 ] && [ ! -s "$W/log" ] && echo 1)"

rm "$U/aw_cali.bin"; image persist $cali
run; check "persist without the file: reported in one line, no error" \
	"$([ $? = 0 ] && [ "$(grep -c 'persist:.*missing' "$W/log")" = 1 ] && [ ! -e "$U/aw_cali.bin" ] && echo 1)"
rm -r "$W/block/persist"
run; check "no partition persist: no error" "$([ $? = 0 ] && grep -q 'no partition persist' "$W/log" && echo 1)"
image persist
run; check "the file comes later" "$([ $? = 0 ] && cmp "$W/orig/persist$cali" "$U/aw_cali.bin" && echo 1)"

rm "$U/lisbon/sensor/ps_cali.json"; image nvcfg /sensor/ps_cali.json
run; check "a file every phone has is missing: error" "$([ $? = 1 ] && echo 1)"
[ $bad = 0 ] && echo "all ok"
exit $bad
