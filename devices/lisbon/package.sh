# SPDX-License-Identifier: GPL-3.0-or-later
# Package tuxling-lisbon (Motorola Moto G60s, MT6785), read by build/packages.sh: the helper programs compiled from
# the sources of this folder and everything of the device besides files/.
# No vendor files are used or packaged: the programs that run next to libraries of the manufacturer are linked
# against empty placeholder libraries, which only provide the DT_NEEDED entries and the symbol names. On the phone
# the real libraries come from the stock data of the device (/run/lisbon-stock).
DEVICE_NAME="Motorola Moto G60s (lisbon)"
DEVICE_ARCH=arm64

# placeholders <work folder> <compiler call> <symbols> <library>...: one empty function per symbol, mtk_* in libmnl,
# dl* in libdl, the rest in libc
placeholders() {
	local w=$1 cc=$2 und=$3 l s; shift 3
	for l; do
		for s in $und; do
			case "$l:$s" in
			mnl:mtk_*|dl:dl*) echo "void $s(void) {}" ;;
			mnl:*|dl:*|c:mtk_*|c:dl*) ;;
			c:*) echo "void $s(void) {}" ;;
			esac
		done > "$w/lib$l.c"
		$cc -fPIC -nostdlib -fno-builtin -w -shared -Wl,-soname,lib$l.so -o "$w/lib$l.so" "$w/lib$l.c"
	done
}

device_build() {
	local B=$1 DE=${DE:?} W und
	export DEB_BUILD_MAINT_OPTIONS=hardening=+all
	eval "$(dpkg-buildflags --export=sh)"

	# Modem services against the glibc of the suite. The ModemManager plugin mtk-eccci is not built here: it uses the
	# internal API of ModemManager and is built with modemmanager itself (package lisbon-mm-plugin-mtk-eccci).
	mkdir -p "$B/modem"
	gcc $CPPFLAGS $CFLAGS -Wall -Wextra -pthread -o "$B/modem/lisbon-mdinit" "$DE/modem/src/lisbon-mdinit.c" $LDFLAGS -pthread
	gcc $CPPFLAGS $CFLAGS -Wall -Wextra -o "$B/modem/lisbon-modem-fsd" "$DE/modem/src/lisbon-modem-fsd.c" $LDFLAGS
	strip --strip-unneeded "$B/modem/lisbon-mdinit" "$B/modem/lisbon-modem-fsd"

	# GNSS host for the bionic linker of the positioning root: libmnl.so and bionic come from the stock data, the
	# linker resolves the symbols there at start (-z now: a missing symbol stops the start).
	W=$B/gnss; mkdir -p "$W"
	CF="--target=aarch64-linux-android31 -ffreestanding -fno-builtin -fno-stack-protector -O2 -Wall -Wextra -Werror"
	clang $CF -fPIE -fvisibility=hidden -c -o "$W/host.o" "$DE/gps/lisbon-mnl-host.c"
	und=$(llvm-nm -u "$W/host.o" | awk '{print $NF}' | sort -u)
	placeholders "$W" "clang $CF" "$und" mnl c dl
	ld.lld -pie -o "$W/lisbon-mnl-host" --dynamic-linker=/system/bin/linker64 -z now -z noexecstack \
		--hash-style=both --build-id=none --export-dynamic-symbol=property_get \
		-e _start "$W/host.o" -L"$W" -lmnl -lc -ldl -s
	llvm-readelf -d "$W/lisbon-mnl-host" | grep -q 'NEEDED.*libmnl.so' || { echo "ERROR: libmnl not linked" >&2; exit 1; }
	llvm-readelf --dyn-syms -W "$W/lisbon-mnl-host" | grep -q ' property_get$' || { echo "ERROR: property_get not exported" >&2; exit 1; }

	# Fingerprint runtime (runs in a root of its own next to the vendor programs)
	W=$B/fingerprint; mkdir -p "$W/bin" "$W/lib"
	local S=$DE/fingerabdruck/src
	# bridge: static against glibc (runs without bionic)
	gcc -O2 -Wall -Wextra -Werror -static -pthread "$S/lisbon-fpc-bridge.c" -o "$W/bin/lisbon-fpc-bridge"
	# gatekeeper helper: runs through LD_PRELOAD under the bionic linker and needs DT_NEEDED on libc.so/libdl.so
	# (bionic sets up libc in their constructor)
	local G="-O2 -Wall -Wextra -Werror -fPIC -nostdlib -fno-stack-protector"
	gcc $G -c "$S/lisbon-fpc-gk.c" -o "$W/gk.o"
	und=$(nm -u "$W/gk.o" | awk '{print $NF}' | sort -u)
	placeholders "$W" gcc "$und" c dl
	gcc $G -shared -Wl,--hash-style=both -Wl,-z,now -Wl,-z,defs -Wl,--no-as-needed "$W/gk.o" "$W/libc.so" "$W/libdl.so" \
		-o "$W/lib/lisbon-fpc-gk.so"
	readelf -d "$W/lib/lisbon-fpc-gk.so" | grep -q 'NEEDED.*\[libc.so\]' || { echo "ERROR: gatekeeper helper without libc.so" >&2; exit 1; }
	# gatekeeper for keyhold: a program for the bionic linker, without a libc of its own
	G="-O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -fPIE -mno-outline-atomics"
	mkdir -p "$W/gatekeeper"
	gcc $G -c "$S/lisbon-gatekeeper.c" -o "$W/gatekeeper/main.o"
	und=$(nm -u "$W/gatekeeper/main.o" | awk '{print $NF}' | sort -u)
	placeholders "$W/gatekeeper" gcc "$und" c dl
	gcc -pie -nostdlib -Wl,--dynamic-linker=/system/bin/linker64 -Wl,--hash-style=both -Wl,-z,now -Wl,-z,defs \
		-Wl,--build-id=none -Wl,-e,_start -Wl,--no-as-needed "$W/gatekeeper/main.o" "$W/gatekeeper/libc.so" \
		"$W/gatekeeper/libdl.so" -o "$W/bin/lisbon-gatekeeper"
	readelf -d "$W/bin/lisbon-gatekeeper" | grep -q 'NEEDED.*\[libc.so\]' || { echo "ERROR: gatekeeper without libc.so" >&2; exit 1; }
	G="-O2 -Wall -Wextra -Werror -fPIC -nostdlib -fno-stack-protector"
	# property replacement (no libc, system calls only)
	gcc -shared -fPIC -nostdlib -ffreestanding -fno-builtin -fno-stack-protector -Os -Wall -Wextra -Werror \
		-Wl,--hash-style=both -Wl,--build-id=none -Wl,-z,max-page-size=4096 \
		-Wl,-soname,liblisbon-propshim.so -o "$W/lib/liblisbon-propshim.so" "$S/lisbon-propshim.c"
	# empty replacement for libion.so: the detection program names it but uses nothing of it
	echo 'void lisbon_libion_ersatz(void) {}' > "$W/ion.c"
	gcc $G -shared -Wl,-soname,libion.so "$W/ion.c" -o "$W/lib/libion.so"
	strip "$W/bin/lisbon-fpc-bridge" "$W/bin/lisbon-gatekeeper" "$W"/lib/*.so

	# Linux side of the fingerprint: rules next to pam_fprintd (PIN after the start, attempts, admin prompts) and the
	# comparison of the finger list of fprintd with the templates of the sensor
	gcc $CPPFLAGS $CFLAGS -Wall -Wextra -Werror -fPIC -shared -o "$W/pam_lisbon_finger.so" "$S/pam_lisbon_finger.c" \
		$LDFLAGS -Wl,-z,defs -lpam -lsystemd
	gcc $CPPFLAGS $CFLAGS -Wall -Wextra -Werror $(pkg-config --cflags libfprint-2 glib-2.0) -o "$W/lisbon-fpc-abgleich" \
		"$S/lisbon-fpc-abgleich.c" $LDFLAGS $(pkg-config --libs libfprint-2 glib-2.0)
	strip --strip-unneeded "$W/pam_lisbon_finger.so" "$W/lisbon-fpc-abgleich"
}

device_package() {
	local K=$1 DE=${DE:?} B=${B:?} b d G F
	install -d -m 755 "$K/usr/lib/lisbon/themen" "$K/usr/lib/lisbon/profile" "$K/usr/sbin"
	install -m 644 "$DE"/themen/*.thema "$DE/themen/LIESMICH" "$K/usr/lib/lisbon/themen/"
	install -m 644 "$DE"/profile/* "$K/usr/lib/lisbon/profile/"
	for b in lisbon-profil lisbon-status; do ln -sfn ../lib/lisbon/$b "$K/usr/sbin/$b"; done
	# Sound (topic ton): UCM description of the card and the test tool lisbon-audio with its test tones
	tree "$DE/audio/ucm2" "$K/usr/share/alsa/ucm2"
	install -d -m 755 "$K/usr/lib/lisbon/audio"
	install -m 755 "$DE/audio/lisbon-audio" "$K/usr/lib/lisbon/audio/"
	install -m 644 "$DE"/audio/*.wav "$K/usr/lib/lisbon/audio/"
	ln -sfn ../lib/lisbon/audio/lisbon-audio "$K/usr/sbin/lisbon-audio"
	# Modem (topic modem): units, rules and scripts from modem/files, lisbon-mdinit and lisbon-modem-fsd
	tree "$DE/modem/files" "$K"
	ln -sfn ../lib/lisbon/modem/lisbon-modem "$K/usr/sbin/lisbon-modem"
	install -m 755 "$B/modem/lisbon-mdinit" "$B/modem/lisbon-modem-fsd" "$K/usr/lib/lisbon/modem/"
	# GNSS (topic gnss): socket, service, rules and geoclue configuration from gps/files; root of the positioning
	# with empty mount points and the host. lisbon-gnss.service binds bionic and libmnl.so read-only from the stock
	# data (/run/lisbon-stock/gnss). postinst creates the user (systemd-sysusers).
	tree "$DE/gps/files" "$K"
	G=$K/usr/lib/lisbon/gnss/wurzel
	for d in dev proc sys tmp system vendor lisbon nv data/vendor/gps data/vendor/log/gps; do install -d -m 755 "$G/$d"; done
	install -m 755 "$B/gnss/lisbon-mnl-host" "$G/lisbon/"
	# Fingerprint (topic fingerabdruck): units, rules, fprintd setting and the PAM service of the lock screen
	# (kde-fingerprint is a conffile of libkscreenlocker6: preinst diverts the Debian version with dpkg-divert,
	# /etc/pam.d/kde-fingerprint becomes a link) from fingerabdruck/files; libfprint with the driver lisbonfpc is a
	# package of its own. Runtime root with mount points (the units bind busybox from busybox-static), start
	# scripts and the helper programs; the units bind the vendor parts read-only from the stock data
	# (/run/lisbon-stock/fingerabdruck). The Gatekeeper and the Keymaster of keyhold (android-tee) run in the same root.
	tree "$DE/fingerabdruck/files" "$K"
	F=$K/usr/lib/lisbon/fingerabdruck/wurzel
	for d in bin system vendor lisbon/bin lisbon/lib dev proc sys tmp var/tmp data mnt/vendor/persist run/lisbon-props \
			run/lisbon-fpc keymaster; do
		install -d -m 755 "$F/$d"
	done
	install -m 644 "$DE/fingerabdruck/wurzel/lisbon/tee-start" "$DE/fingerabdruck/wurzel/lisbon/ident" \
		"$DE/fingerabdruck/wurzel/lisbon/hal" "$DE/fingerabdruck/wurzel/lisbon/keymaster" "$F/lisbon/"
	: > "$F/bin/busybox"
	install -m 755 "$B/fingerprint/bin/lisbon-fpc-bridge" "$B/fingerprint/bin/lisbon-gatekeeper" "$F/lisbon/bin/"
	install -m 644 "$B/fingerprint"/lib/*.so "$F/lisbon/lib/"
	# postinst enters the profiles lisbon-fingerabdruck-admin/-pin into common-auth with pam-auth-update
	install -D -m 644 "$B/fingerprint/pam_lisbon_finger.so" "$K/usr/lib/aarch64-linux-gnu/security/pam_lisbon_finger.so"
	install -m 755 "$B/fingerprint/lisbon-fpc-abgleich" "$K/usr/lib/lisbon/"
}
