# SPDX-License-Identifier: GPL-3.0-or-later
# Package tuxling-enchilada (OnePlus 6, SDM845), read by build/packages.sh: files/ and the charging screen.
DEVICE_NAME="OnePlus 6 (enchilada)"
DEVICE_ARCH=arm64
# A modem object per SIM (60-enchilada-modem.rules) needs the plugin qcom-soc of pocket-debs. The calibrated voice
# processing (UCM verbs for calls) needs a q6voiced that reports the answer of a call: without it the echo canceller
# never starts to work, and the mute switch is not reset after a call. The change of the microphone in a muted call
# needs a libspa that keeps the switch (enchilada-call-mute.lua)
DEVICE_FIELDS="Breaks: modemmanager (<< 1.24.2-2+pd19), qcom-phone-utils (<< 0.4.5.git20260709.0e691af-0pd6), libspa-0.2-modules (<< 1.6.12-1+pd8)"
device_build() {
	export DEB_BUILD_MAINT_OPTIONS=hardening=+all
	eval "$(dpkg-buildflags --export=sh)"
	# the fonts are embedded by their name relative to the working folder
	(cd "${S:?}/common/src/tuxling-screen" \
		&& gcc $CPPFLAGS $CFLAGS -Wall -Wextra -o "$1/tuxling-screen" tuxling-screen.c $LDFLAGS -lm)
	strip --strip-unneeded "$1/tuxling-screen"
}
device_package() {
	install -D -m 755 "$B/tuxling-screen" "$1/usr/lib/tuxling/tuxling-screen"
}
