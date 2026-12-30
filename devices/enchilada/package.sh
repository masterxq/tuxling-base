# SPDX-License-Identifier: GPL-3.0-or-later
# Package tuxling-enchilada (OnePlus 6, SDM845), read by build/packages.sh: files/ and the charging screen.
DEVICE_NAME="OnePlus 6 (enchilada)"
DEVICE_ARCH=arm64
device_build() {
	export DEB_BUILD_MAINT_OPTIONS=hardening=+all
	eval "$(dpkg-buildflags --export=sh)"
	# the fonts are embedded by their name relative to the working folder
	(cd "${S:?}/common/src/tuxling-screen" \
		&& gcc $CPPFLAGS $CFLAGS -Wall -Wextra -o "$1/tuxling-screen" tuxling-screen.c $LDFLAGS -lm)
	strip --strip-unneeded "$1/tuxling-screen"
}
device_package() {
	tree "$S/common/gnss-qcom" "$1"
	install -D -m 755 "$B/tuxling-screen" "$1/usr/lib/tuxling/tuxling-screen"
}
