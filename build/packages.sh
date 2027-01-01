#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Inner part of build.sh, runs in the build container (build/Dockerfile) as root:
#   /src  this repository (read only)    /out  result folder
# Environment: VERSION, SOURCE_DATE_EPOCH, DEVICES, UI (set by build.sh), HOST_UID/HOST_GID (owner of the results).
set -euo pipefail
S=/src
CO=$S/common
MAINT="masterxq <masterxq@users.noreply.github.com>"
log() { echo "=== $(date +%H:%M:%S) packages: $*"; }
W=$(mktemp -d /tmp/packages.XXXXXX)
trap 'chown -R "$HOST_UID:$HOST_GID" /out 2>/dev/null || true' EXIT
find /out -maxdepth 1 \( -name '*.deb' -o -name SHA256SUMS -o -name VERSION \) -delete

# Package lists: one package per line or separated by blanks, # starts a comment; missing files do not count
list() { for l; do [ ! -f "$l" ] || cat "$l"; done | sed -e 's/#.*//' | tr -s ' \t' '\n\n' | grep -v '^$' | LC_ALL=C sort -u || true; }
ALL_WITHOUT=$(list "$S"/devices/*/ohne.list)
SHARED=$(list "$CO"/pakete/*.list "$CO/pakete/oberflaeche/$UI.list" "$CO/pakete/tuxling/eigene.list")
# common packages no device deselects -> tuxling-common; every other device brings the deselected ones itself
C_DEPS=$(comm -23 <(echo "$SHARED") <(echo "$ALL_WITHOUT"))
# packages that have to be at least this new: "<package> <version>" per line
MINIMUM=$(sed -e 's/#.*//' "$CO/pakete/tuxling/mindestversionen.list" | awk 'NF == 2 { printf "%s (>= %s)\n", $1, $2 } NF && NF != 2 { exit 1 }')
C_DEPS=$( { awk 'NR == FNR { minimum[$1]; next } !($1 in minimum)' <(echo "$MINIMUM") <(echo "$C_DEPS"); echo "$MINIMUM"; } | LC_ALL=C sort)

# tree <source> <target>: files with mode 755 (executable in the repository) or 644, folders 755, links as links;
# shell scripts are checked with sh -n or bash -n
tree() {
	[ -d "$1" ] || return 0
	mkdir -p "$2"
	(cd "$1" && find . -mindepth 1 | LC_ALL=C sort) | while IFS= read -r f; do
		f=${f#./}
		if [ -L "$1/$f" ]; then
			ln -sfn "$(readlink "$1/$f")" "$2/$f"
		elif [ -d "$1/$f" ]; then
			mkdir -p "$2/$f"
		elif [ -x "$1/$f" ]; then
			install -D -m 755 "$1/$f" "$2/$f"
			case "$(head -c 64 "$2/$f" | head -n 1)" in
			'#!/bin/sh'*) sh -n "$2/$f" ;;
			'#!/bin/bash'*|'#!/usr/bin/bash'*) bash -n "$2/$f" ;;
			esac
		else
			install -D -m 644 "$1/$f" "$2/$f"
		fi
	done
}

# package scripts from <folder> (preinst, postinst, prerm, postrm, triggers) to DEBIAN/
scripts() {   # scripts <folder> <package tree>
	local s
	mkdir -p "$2/DEBIAN"
	for s in preinst postinst prerm postrm; do
		[ -f "$1/$s" ] || continue
		install -m 755 "$1/$s" "$2/DEBIAN/$s"
		sh -n "$2/DEBIAN/$s" || { echo "ERROR: $1/$s" >&2; exit 1; }
	done
	if [ -f "$1/triggers" ]; then install -m 644 "$1/triggers" "$2/DEBIAN/triggers"; fi
}

# commas <lines>: a Depends field
commas() { grep -v '^$' | paste -sd, | sed 's/,/, /g'; }

# deb <package tree> <name> <architecture> <depends> <description (first line)> [<further lines>] [<fields>]
# <fields>: further control fields, one "<Field>: <value>" per line
deb() {
	local K=$1 n=$2 a=$3 d=$4 b=$5 l=${6:-} f=${7:-}
	mkdir -p "$K/DEBIAN"
	find "$K" -path "$K/DEBIAN" -prune -o -type d -exec chmod 755 {} +
	find "$K" -path "$K/DEBIAN" -prune -o -type f -perm /022 -exec chmod go-w {} +
	(cd "$K" && find . -path ./DEBIAN -prune -o -type f -print | LC_ALL=C sort | sed 's|^\./||' | xargs -r -d '\n' md5sum) > "$K/DEBIAN/md5sums"
	[ -s "$K/DEBIAN/md5sums" ] || rm -f "$K/DEBIAN/md5sums"
	{
		echo "Package: $n"
		echo "Source: tuxling-base"
		echo "Version: $VERSION"
		echo "Architecture: $a"
		echo "Maintainer: $MAINT"
		echo "Section: admin"
		echo "Priority: optional"
		[ -z "$d" ] || echo "Depends: $d"
		[ -z "$f" ] || printf '%s\n' "$f"
		echo "Installed-Size: $(du -sk --exclude=DEBIAN "$K" | cut -f1)"
		echo "Description: $b"
		[ -z "$l" ] || printf '%s\n' "$l" | sed 's/^/ /'
	} > "$K/DEBIAN/control"
	chmod 644 "$K/DEBIAN/control" "$K"/DEBIAN/md5sums 2>/dev/null || true
	find "$K" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
	dpkg-deb --root-owner-group -Zxz --build "$K" "/out/${n}_${VERSION}_$a.deb" >/dev/null
	log "$n $VERSION ($a): $(du -k "/out/${n}_${VERSION}_$a.deb" | cut -f1) KiB"
}

log "version $VERSION, devices: $(echo $DEVICES)"

# ---- tuxling-common ----
# Replaces tuxling-lisbon: tuxling-kernel-select was in that package before
K=$W/common
tree "$CO/files" "$K"
tree "$CO/aussehen/files" "$K"
# defaults of org.kde.breeze.mobile (wallpaper, splash); preinst diverts the Debian version with dpkg-divert
install -D -m 644 "$CO/aussehen/breeze-mobile.defaults" \
	"$K/usr/share/plasma/look-and-feel/org.kde.breeze.mobile/contents/defaults"
scripts "$CO/paket" "$K"
deb "$K" tuxling-common all "$(echo "$C_DEPS" | commas)" "tuxling: integration shared by all phones" \
"Configuration, services and scripts of the tuxling phone system that every
device uses (package sources, session, login, SSH, journal, appearance, USB
network to the PC). Depends on the packages of the common package lists." \
"Provides: mobile-usb-networking
Conflicts: mobile-usb-networking
Replaces: mobile-usb-networking, tuxling-lisbon (<< $VERSION), tuxling-enchilada (<< $VERSION)"

# ---- tuxling-fingerprint ----
# for phones with a fingerprint sensor: a package of its own, as it has compiled parts and changes the login. Its files were
# in tuxling-lisbon before.
FP=$CO/fingerprint
K=$W/fingerprint
A=$(dpkg --print-architecture)
tree "$FP/files" "$K"
(
	export DEB_BUILD_MAINT_OPTIONS=hardening=+all
	eval "$(dpkg-buildflags --export=sh)"
	P=$K/usr/lib/$(dpkg-architecture -qDEB_HOST_MULTIARCH)/security
	mkdir -p "$P" "$K/usr/lib/tuxling"
	gcc $CPPFLAGS $CFLAGS -Wall -Wextra -Werror -fPIC -shared -o "$P/pam_tuxling_finger.so" "$FP/src/pam_tuxling_finger.c" \
		$LDFLAGS -Wl,-z,defs -lpam -lsystemd
	chmod 644 "$P/pam_tuxling_finger.so"
	# the earlier name: a common-auth the administrator changed is not rewritten and still has it
	ln -s pam_tuxling_finger.so "$P/pam_lisbon_finger.so"
	gcc $CPPFLAGS $CFLAGS -Wall -Wextra -Werror $(pkg-config --cflags libfprint-2 glib-2.0) \
		-o "$K/usr/lib/tuxling/fingerprint-sync" "$FP/src/fingerprint-sync.c" $LDFLAGS $(pkg-config --libs libfprint-2 glib-2.0)
	strip --strip-unneeded "$P/pam_tuxling_finger.so" "$K/usr/lib/tuxling/fingerprint-sync"
)
scripts "$FP/paket" "$K"
deb "$K" tuxling-fingerprint "$A" "$( { echo "tuxling-common (= $VERSION)"; list "$FP/depends.list"; } | commas)" \
	"tuxling: fingerprint for lock screen and administrator prompts" \
"PAM rules around pam_fprintd (PIN first after the start, limit of attempts)
and the comparison of the fingers of fprintd with those of the sensor. For
phones with a sensor; their package brings the driver." \
"Replaces: tuxling-lisbon (<< $VERSION)"

# Only devices with a Qualcomm location service select this package.
K=$W/gnss-qcom
tree "$CO/gnss-qcom/files" "$K"
scripts "$CO/gnss-qcom/paket" "$K"
deb "$K" tuxling-gnss-qcom all "tuxling-common, python3 (>= 3.11), python3-dbus, ca-certificates, geoclue-2.0, polkitd, systemd" \
    "tuxling: receive satellite positions from a Qualcomm modem"

# ---- tuxling-<device> ----
# devices/<device>/package.sh sets DEVICE_NAME and DEVICE_ARCH and defines
#   DEVICE_FIELDS                   further control fields (optional), one "<Field>: <value>" per line
#   device_build <work folder>      compile the helper programs of the device into the work folder
#   device_package <package tree>   add everything besides files/ to the package tree (may use tree; B is the work
#                                   folder of device_build, DE the folder of the device)
for DEVICE in $DEVICES; do (
	DE=$S/devices/$DEVICE
	B=$W/build-$DEVICE; mkdir -p "$B"
	. "$DE/package.sh"
	case "$DEVICE_ARCH" in all|"$(dpkg --print-architecture)") ;;
	*) echo "ERROR: tuxling-$DEVICE is $DEVICE_ARCH, this container is $(dpkg --print-architecture)" >&2; exit 1 ;;
	esac
	WITHOUT=$(list "$DE/ohne.list")
	D_DEPS=$( { list "$DE"/pakete/*.list "$DE/pakete/tuxling/eigene.list"
		comm -12 <(echo "$SHARED") <(echo "$ALL_WITHOUT") | comm -23 - <(echo "$WITHOUT"); } | grep -v '^$' | LC_ALL=C sort -u)
	device_build "$B"
	K=$W/device-$DEVICE
	tree "$DE/files" "$K"
	device_package "$K"
	scripts "$DE/paket" "$K"
	deb "$K" "tuxling-$DEVICE" "$DEVICE_ARCH" "$( { echo "tuxling-common (= $VERSION)"; echo "$D_DEPS"; } | commas)" \
		"tuxling: integration of the $DEVICE_NAME" \
"Configuration, services, scripts and helper programs of the tuxling phone
system for this device. Depends on tuxling-common, the device packages
and the kernel." \
"Protected: yes${DEVICE_FIELDS:+
$DEVICE_FIELDS}"
) done

(cd /out && sha256sum ./*.deb | sed 's|\./||' > SHA256SUMS)
echo "$VERSION" > /out/VERSION
log "done: $(find /out -maxdepth 1 -name '*.deb' | wc -l) packages"
