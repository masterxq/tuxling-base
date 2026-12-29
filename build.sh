#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the Debian packages of the tuxling base system from this repository:
#
#   tuxling-common      (all) common/files, the appearance (common/aussehen) and the package scripts common/paket/;
#                       depends on the packages of the common package lists (common/pakete/*.list, the list of the
#                       user interface and tuxling/eigene.list) except those a device deselects in its ohne.list
#   tuxling-fingerprint common/fingerprint: PAM rules and the comparison of the finger lists, for phones with a sensor
#   tuxling-<device>    devices/<device>/files, the parts devices/<device>/package.sh adds (helper programs are
#                       compiled here) and the package scripts devices/<device>/paket/; depends on tuxling-common of
#                       the same version, on the package lists of the device and on the common packages another
#                       device deselects
#
#   ./build.sh [--device <codename>]... [--ui <name>] [--out <folder>] [--draft] [--fresh]
#
#   --device   build only this device (may be given several times); default: every folder under devices/
#   --ui       user interface, a list common/pakete/oberflaeche/<name>.list (default plasma-mobile)
#   --out      result folder (default out/): *.deb, SHA256SUMS, VERSION
#   --draft    allow uncommitted changes; the version then ends in +draft<time>
#   --fresh    build the container image again without the cache (new package state of the suite)
#
# Version: time of the commit (UTC) and commit, e.g. 20261211.013800+g1d96603a. All packages of one build carry the
# same version; tuxling-<device> depends on exactly that version of tuxling-common, so publish them together.
# The build runs in a container of the Debian suite of the phone for linux/arm64 (build/Dockerfile; needs docker and,
# on another architecture, qemu-user with binfmt). On the phone an update is "apt upgrade".
set -euo pipefail
RP=$(cd "$(dirname "$0")" && pwd)
DEVICES='' UI=plasma-mobile OUT='' DRAFT=0 FRESH=''
while [ $# -gt 0 ]; do
	case "$1" in
		--device) DEVICES="$DEVICES $2"; shift ;;
		--ui) UI=$2; shift ;;
		--out) OUT=$2; shift ;;
		--draft) DRAFT=1 ;;
		--fresh) FRESH="--no-cache --pull" ;;
		*) echo "unknown option: $1" >&2; exit 2 ;;
	esac
	shift
done
[ -n "$DEVICES" ] || DEVICES=$(cd "$RP/devices" && ls)
for d in $DEVICES; do
	[ -f "$RP/devices/$d/package.sh" ] || { echo "ERROR: unknown device $d (devices/$d/package.sh missing)" >&2; exit 1; }
done
[ -f "$RP/common/pakete/oberflaeche/$UI.list" ] || { echo "ERROR: unknown user interface $UI" >&2; exit 1; }
OUT=${OUT:-$RP/out}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

DIRTY=$(git -C "$RP" status --porcelain)
[ -z "$DIRTY" ] || [ $DRAFT = 1 ] \
	|| { echo "ERROR: uncommitted changes (commit them or use --draft):" >&2; echo "$DIRTY" | head -20 >&2; exit 1; }
SDE=$(git -C "$RP" log -1 --format=%ct)
VERSION=$(TZ=UTC git -C "$RP" log -1 --format=%cd --date=format-local:%Y%m%d.%H%M%S)+g$(git -C "$RP" rev-parse --short=8 HEAD)
[ -z "$DIRTY" ] || VERSION=$VERSION+draft$(date -u +%Y%m%d%H%M%S)

. "$RP/common/suite.conf"
IMAGE=tuxling-base-build:$SUITE
# shellcheck disable=SC2086
docker build -q $FRESH --platform linux/arm64 --build-arg SUITE="$SUITE" -t "$IMAGE" - < "$RP/build/Dockerfile" > /dev/null
exec docker run --rm --platform linux/arm64 \
	-e VERSION="$VERSION" -e SOURCE_DATE_EPOCH="$SDE" -e DEVICES="$DEVICES" -e UI="$UI" \
	-e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" \
	-v "$RP:/src:ro" -v "$OUT:/out" "$IMAGE" bash /src/build/packages.sh
