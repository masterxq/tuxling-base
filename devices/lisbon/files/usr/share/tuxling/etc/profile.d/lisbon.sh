# SPDX-License-Identifier: GPL-3.0-or-later
# tuxling: shipped as /usr/share/tuxling/etc/profile.d/lisbon.sh, /etc holds a link to it; every update replaces it.
# Own settings belong in a separate file in /etc/profile.d/. To replace this file, remove the link and put a
# copy in its place; the copy then misses later changes.
# hint at login when the start profile differs from the default or a theme is in fallback
if [ -r /run/lisbon/profil.aktiv ]; then
	_a=$(sed -n 's/^anfrage=//p' /run/lisbon/profil.aktiv); _f=$(sed -n 's/^fallback=//p' /run/lisbon/profil.aktiv)
	[ "$_a" = standard ] || echo "lisbon: Startprofil '$_a' (lisbon-profil status)"
	[ -z "$_f" ] || echo "lisbon: Thema im fallback: $_f (lisbon-profil wache)"
	unset _a _f
fi
