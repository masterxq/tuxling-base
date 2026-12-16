# SPDX-License-Identifier: GPL-3.0-or-later
# tuxling: shipped as /usr/share/tuxling/etc/profile.d/tuxling-xdg.sh, /etc holds a link to it; every update replaces it.
# Own settings belong in a separate file in /etc/profile.d/. To replace this file, remove the link and put a
# copy in its place; the copy then misses later changes.
# Defaults of tuxling for KDE and other XDG programs, searched after /etc/xdg (login shells, also the Plasma session
# started by Plasma Login; the systemd user manager reads /usr/lib/environment.d/40-tuxling-xdg.conf).
case ":${XDG_CONFIG_DIRS:-/etc/xdg}:" in
*:/usr/share/tuxling/xdg:*) ;;
*) XDG_CONFIG_DIRS=${XDG_CONFIG_DIRS:-/etc/xdg}:/usr/share/tuxling/xdg; export XDG_CONFIG_DIRS ;;
esac
