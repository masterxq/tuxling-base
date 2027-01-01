#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Rules of common/files/usr/lib/tuxling/data-sim.sh against simulated NetworkManager profiles. Runs on the PC without
# root, system bus or modem.
set -eu
export LC_ALL=C
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
DATA_SIM_STATE=$tmp/state/data-sim
DATA_SIM_ENDED=$tmp/state/ended
. "$(dirname "$0")/../common/files/usr/lib/tuxling/data-sim.sh"
data_sim_notify() { echo notice >> "$tmp/notices"; }
nmcli() {
	case "$1:$2" in
	-t:-f)
		if [ "${6:-}" = --active ]; then
			for f in $(cat "$tmp/active"); do echo "$f:gsm"; done
			return 0
		fi
		# the APN detection adds a profile between the decision and the writing
		if [ -e "$tmp/add" ]; then
			echo >> "$tmp/add"
			[ "$(wc -l < "$tmp/add")" != 2 ] || profile N 202 no
		fi
		(cd "$tmp/p" && for f in *.sim; do echo "${f%.sim}:gsm"; done; echo "wlan:802-11-wireless") ;;
	-g:gsm.sim-id) cat "$tmp/p/$6.sim" ;;
	-g:gsm.device-id) cat "$tmp/p/$6.dev" ;;
	-g:connection.autoconnect) cat "$tmp/p/$6.auto" ;;
	-g:connection.timestamp) cat "$tmp/p/$6.time" 2>/dev/null || echo 0 ;;
	-w:10) [ "$3:$4" = c:down ] || return 1; sed -i "/^$6\$/d" "$tmp/active"; echo "down $6" >> "$tmp/links" ;;
	-w:0) [ "$3:$4" = c:up ] && [ "${broken:-}" != up ] || return 1; echo "$6" >> "$tmp/active"; echo "up $6" >> "$tmp/links" ;;
	c:modify)
		[ "${broken:-}" != "$4:$5" ] || return 1
		echo "$4" >> "$tmp/writes"
		case "$5" in
		gsm.device-id) echo "$6" > "$tmp/p/$4.dev" ;;
		connection.autoconnect) echo "$6" > "$tmp/p/$4.auto" ;;
		*) return 1 ;;
		esac ;;
	*) return 1 ;;
	esac
}
fail() { echo "FAILED: $case: $*" >&2; exit 1; }
# profile <name> <card> <autoconnect> [device-id]
profile() { echo "$2" > "$tmp/p/$1.sim"; echo "$3" > "$tmp/p/$1.auto"; echo "${4:-}" > "$tmp/p/$1.dev"; }
new() {
	case=$1
	rm -rf "$tmp/p" "$tmp/state"; mkdir "$tmp/p"; : > "$tmp/active"; : > "$tmp/notices"; : > "$tmp/writes"; : > "$tmp/links"
	data_sim_forget= broken=
	profile A 101 yes; profile B 202 no; profile U '' no port1
}
# cards <card in slot 1> <card in slot 2>: - for an empty slot
cards() {
	icc1=${1#-} icc2=${2#-} dev1=port1 dev2=port2
	case "$1:$2" in -:-) n=0 ;; -:*) n=2 ;; *:-) n=1 ;; *) n=12 ;; esac
	data_sim_update $n 1 || fail "update $1 $2"
}
# expect <slot> <profiles that connect by themselves> <notices>
expect() {
	got=$(cd "$tmp/p" && grep -lx yes ./*.auto | sed 's|^\./||; s|\.auto$||' | tr '\n' ' ') || true
	[ "$data_slot|${got% }|$(wc -l < "$tmp/notices")" = "$1|$2|$3" ] ||
		fail "expected $1|$2|$3, got $data_slot|${got% }|$(wc -l < "$tmp/notices")"
}

new "cards change places"
cards 101 202; expect 1 A 0
cards 202 101; expect 2 A 0

new "profile bound to a slot follows its card"
profile A 101 yes port1
cards 101 202; cards 202 101; expect 2 A 0
[ "$(cat "$tmp/p/A.dev")" = port2 ] || fail "still bound to the old slot"
[ "$(cat "$tmp/p/B.dev")" = port1 ] || fail "profile without a binding was not bound"
[ "$(cat "$tmp/p/U.dev")" = port1 ] || fail "profile without a card was changed"

new "a profile without a binding is bound, and only once"
cards 101 202
[ "$(cat "$tmp/p/A.dev")$(cat "$tmp/p/B.dev")" = port1port2 ] || fail "not bound"
: > "$tmp/writes"; cards 101 202; [ ! -s "$tmp/writes" ] || fail "written again"

new "data SIM removed and back"
cards 101 202; cards - 202; expect 2 A 1
cards - 202; expect 2 A 1
cards 101 202; expect 1 A 1

new "data SIM removed while the phone is off, back in the other slot"
cards 101 202; cards 202 -; expect 1 A 1
cards 202 101; expect 2 A 1

new "mobile data switched on for the other card meanwhile"
cards 101 202; cards - 202
echo yes > "$tmp/p/B.auto"
cards 101 202; expect 2 B 1
cards 202 101; expect 1 B 1

new "the same with a run and an empty phone in between"
cards 101 202; cards - 202
echo yes > "$tmp/p/B.auto"
cards - 202; expect 2 "A B" 1
cards - -; cards 101 202; expect 2 B 1

new "a profile created for the other card meanwhile"
rm "$tmp"/p/B.*
cards 101 202; cards - 202
profile C 202 yes
cards 101 202; expect 2 C 1

new "choice in the settings with both cards"
cards 101 202
echo no > "$tmp/p/A.auto"; echo yes > "$tmp/p/B.auto"
cards 101 202; expect 2 B 0
echo yes > "$tmp/p/A.auto"; echo no > "$tmp/p/B.auto"
cards 101 202; expect 1 A 0

new "new card with an old profile gets no mobile data"
profile C 303 yes
cards 101 202; cards 101 303; expect 1 A 0

new "mobile data off stays off, also with a new card"
echo no > "$tmp/p/A.auto"; profile C 303 yes
cards 101 202; cards 101 303; expect 1 "" 0

new "both cards replaced"
profile C 303 yes; profile D 404 yes
cards 101 202; cards 303 404; expect 1 A 1

new "nothing remembered: the card that connects by itself"
cards 202 101; expect 2 A 0
new "nothing remembered: two profiles of one card"
profile A2 101 yes
cards 202 101; expect 2 "A A2" 0

new "nothing remembered, both connect by themselves: the connected card"
echo yes > "$tmp/p/B.auto"; echo B > "$tmp/active"; echo 900 > "$tmp/p/A.time"
cards 101 202; expect 2 B 0
[ "$(cat "$tmp/active")" = B ] || fail "disconnected"
new "nothing remembered, both connect by themselves: the card used last"
echo yes > "$tmp/p/B.auto"; echo 100 > "$tmp/p/A.time"; echo 200 > "$tmp/p/B.time"
cards 101 202; expect 2 B 0
new "nothing remembered, both connect by themselves, never used: the default slot"
echo yes > "$tmp/p/B.auto"
cards 101 202; expect 1 A 0
new "first and only card keeps mobile data"
cards 101 -; expect 1 A 0

new "returning card connected before the rules ran"
cards 101 202; cards - 202
echo yes > "$tmp/p/B.auto"; echo A > "$tmp/active"
cards 101 202; expect 2 B 1
[ ! -s "$tmp/active" ] || fail "still connected"
new "wrong card connected after changing places while the phone was off"
profile A 101 yes port1; profile B 202 no port2
cards 101 202; echo B > "$tmp/active"
cards 202 101; expect 2 A 0
[ ! -s "$tmp/active" ] || fail "still connected"
new "the data SIM stays connected"
cards 101 202; printf 'A\nwlan\n' > "$tmp/active"
cards 101 202
[ "$(wc -l < "$tmp/active")" = 2 ] || fail "disconnected"

new "data SIM connected in the wrong slot before the rules ran"
echo A > "$tmp/active"
cards 101 202
[ "$(tr '\n' ' ' < "$tmp/links")" = "down A up A " ] || fail "not connected again"
: > "$tmp/links"; cards 101 202; [ ! -s "$tmp/links" ] || fail "connected again without need"
cards 202 101
[ "$(tr '\n' ' ' < "$tmp/links")" = "down A up A " ] || fail "not connected again after changing places"
new "profile of a missing card connected with the other card"
cards 101 202; printf 'A\nwlan\n' > "$tmp/active"
cards 303 202
[ "$(cat "$tmp/active")" = wlan ] || fail "still connected"
: > "$tmp/links"; cards - -; cards 303 202; [ ! -s "$tmp/links" ] || fail "connected without its card"
cards 101 202
[ "$(cat "$tmp/links")" = "up A" ] || fail "card back: not connected again"
echo wlan > "$tmp/active"; : > "$tmp/links"; cards 101 202
[ ! -s "$tmp/links" ] || fail "connected again what the user ended"
new "data SIM cannot be connected again at once"
echo A > "$tmp/active"; broken=up
icc1=101 icc2=202 dev1=port1 dev2=port2; rc=0; data_sim_update 12 1 || rc=$?
[ $rc = 3 ] && [ -s "$DATA_SIM_STATE" ] || fail "returned $rc"
broken=; cards 101 202
[ "$(cat "$tmp/active")" = A ] || fail "not connected by the next run"
new "ended connection of a card that is not the data SIM any more"
cards 101 202; echo A > "$tmp/active"; cards 303 202
echo yes > "$tmp/p/B.auto"; : > "$tmp/links"
cards 101 202; [ ! -s "$tmp/links" ] || fail "connected"

new "profile added while the rules run"
cards 101 -; : > "$tmp/writes"; : > "$tmp/add"
icc1=101 icc2=202 dev1=port1 dev2=port2; data_sim_decide 12 1 keep
rc=0; data_sim_apply 2>/dev/null || rc=$?
[ $rc = 2 ] && [ ! -s "$tmp/writes" ] || fail "returned $rc"
rm "$tmp/p/"N.*; : > "$tmp/add"; cards 101 202 2>/dev/null; expect 1 A 0
[ "$(cat "$tmp/p/N.dev")" = port2 ] || fail "new profile not bound"
rm "$tmp/add"
new "run taken back: connected again"
cards 101 202; echo B > "$tmp/active"
(data_sim_save() { return 1; }; data_sim_update 12 1) && fail "no error"
[ "$(tr '\n' ' ' < "$tmp/links")" = "down B up B " ] || fail "not connected again"

new "remembered card forgotten: the default slot"
cards 202 101; expect 2 A 0
data_sim_forget=1
cards 202 101; expect 1 "" 0

new "unknown cards change nothing"
cards 101 202; before=$(cat "$DATA_SIM_STATE"); : > "$tmp/writes"
echo yes > "$tmp/p/B.auto"
for n in unknown "" 21; do
	rc=0; data_sim_update "$n" || rc=$?
	[ $rc = 2 ] || fail "accepted '$n'"
done
icc2=; rc=0; data_sim_update 12 || rc=$?
[ $rc = 2 ] || fail "accepted a card without identifier"
[ "$before" = "$(cat "$DATA_SIM_STATE")" ] && [ ! -s "$tmp/writes" ] && [ ! -s "$tmp/notices" ] || fail "wrote"

new "slot 2 reported late after the start"
profile A 101 no; profile B 202 yes
cards 101 202; expect 2 B 0
icc1=101 icc2=; ! data_sim_update unknown || fail "accepted"
cards 101 202; expect 2 B 0

new "a choice between decision and writing wins"
cards 101 202
data_sim_decide 12 1 keep
echo yes > "$tmp/p/B.auto"; echo no > "$tmp/p/A.auto"; : > "$tmp/writes"
if data_sim_apply 2>/dev/null; then fail "overwrote the choice"; fi
[ ! -s "$tmp/writes" ] || fail "wrote"
cards 101 202; expect 2 B 0

new "explicit choice, two profiles, undo"
profile C 202 no
cards 101 202
echo port1 > "$tmp/p/C.dev"
if data_sim_decide 12 1 on 2 2>/dev/null; then fail "guessed a profile"; fi
if data_sim_decide 12 1 on 1 C 2>/dev/null; then fail "profile of the other card"; fi
data_sim_decide 12 1 on 2 C; data_sim_apply; expect 2 C 0
[ "$(cat "$tmp/p/C.dev")" = port2 ] || fail "not bound to the slot of its card"
data_sim_undo; expect 2 A 0
[ "$(cat "$tmp/p/C.dev")" = port1 ] || fail "binding not restored"

new "failed write leaves no trace"
cards 101 202; before=$(cat "$DATA_SIM_STATE")
echo port2 > "$tmp/p/A.dev"; echo port1 > "$tmp/p/B.dev"; echo yes > "$tmp/p/B.auto"
broken=B:gsm.device-id
if (data_sim_update 12 1) 2>/dev/null; then fail "error not reported"; fi
[ "$(cat "$tmp/p/A.dev")$(cat "$tmp/p/B.auto")$(cat "$DATA_SIM_STATE")" = "port2yes$before" ] || fail "not restored"

new "state holds no card identifiers"
cards 101 202
[ "$(stat -c %a "$DATA_SIM_STATE")" = 600 ] || fail "mode"
! grep -Eq '(=| )(101|202)( |$)' "$DATA_SIM_STATE" || fail "identifier in the state"
echo "data SIM rules: OK"
