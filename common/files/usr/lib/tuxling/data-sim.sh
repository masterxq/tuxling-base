# SPDX-License-Identifier: GPL-3.0-or-later
# Which SIM carries mobile data on a phone with a modem object per SIM slot. Shell library (POSIX sh), the same rules
# for every device; it knows slots, card identifiers (ICCID) and NetworkManager profiles, no modem commands.
#
# Rules:
#   - The data SIM is a card, not a slot: it stays the data SIM when the cards change places.
#   - Data SIM removed: the remaining card takes the role, mobile data goes off, a notification says so.
#   - Data SIM back: it is the data SIM again with its profile, unless mobile data was switched on for the other card
#     meanwhile. Then that card stays the data SIM.
#   - At most one card connects by itself, and only the data SIM stays connected. Another card, also a new one, does not
#     take over from a remembered data SIM. The first card ever keeps what its profile says.
#   - Nothing remembered and both cards connect by themselves: the connected one, else the one used last.
#   - Profiles of a missing card and profiles without a card (gsm.sim-id) are not touched.
#   - The profile of an inserted card is bound to its slot (gsm.device-id) and follows the card to the other slot.
#     Without that NetworkManager tries it on the modem object of the other card as long as it does not know the SIMs.
#     A connection that came up there before the rules ran is ended; the one of the data SIM starts again in its slot.
#   - While it is not certain which cards are inserted, nothing is decided, written or notified.
#
# The caller holds a lock over a whole run, sets
#   icc1 icc2                 ICCID of the card in the slot, empty without a card
#   dev1 dev2                 device identifier of the modem object of the slot (gsm.device-id)
#   DATA_SIM_STATE            state file (default below)
#   DATA_SIM_ENDED            connections ended by the rules, until the next start (default below)
# and calls either data_sim_update, or the steps one by one when it has work to do in between:
#   data_sim_decide <slots> <default slot> keep|on [slot] [uuid]
#                             <slots>: 12, 1, 2, 0 or unknown. keep: apply the rules; on: the user chose this slot (and
#                             profile). Sets data_slot, data_action (keep, on, off) and data_profile. Writes nothing.
#                             data_sim_forget=1 before the call: the remembered card does not count any more.
#                             Returns 2 when the cards are not certain, 1 on errors.
#   data_sim_unchanged        the profiles are still those of the decision
#   data_sim_apply            write the profiles; returns 2 when they changed since the decision (nothing is written,
#                             decide again), 1 on errors. Sets
#                             data_sim_pending=1 when NetworkManager did not take the connection of the data SIM yet
#   data_sim_undo             take back what data_sim_apply wrote
#   data_sim_save             remember the decision
#   data_sim_notify_change    the notification, if the decision needs one
# State (cards only as checksums): data_sim the chosen card, last the card in effect, off the cards without automatic
# connection. When one of these connects by itself later, the user switched mobile data on for it.
: "${DATA_SIM_STATE:=/var/lib/tuxling/data-sim}"
: "${DATA_SIM_ENDED:=/run/tuxling/data-sim-ended}"

data_sim_error() { echo "data-sim: ERROR: $*" >&2; }
data_sim_hash() {
	[ -n "$1" ] || return 0
	printf '%s' "$1" | sha256sum | cut -d' ' -f1
}
data_sim_saved() { sed -n "s/^$1=//p" "$DATA_SIM_STATE" 2>/dev/null | head -n 1; }
data_sim_id() { case "$1" in 1) echo "$ds_id1" ;; 2) echo "$ds_id2" ;; esac; }
data_sim_slot_of() {
	case "$1" in "") ;; "$ds_id1") echo 1 ;; "$ds_id2") echo 2 ;; esac
}

# Profiles of the inserted cards: lines "<uuid> <slot> ok|old:<device-id> <autoconnect>" in ds_profiles, slots with
# automatic connection in ds_auto_slots, cards with automatic connection, inserted or not, in ds_auto_ids.
# Only an ICCID identifies a card. A device ID describes its slot and never assigns a profile to a card.
data_sim_read() {
	ds_profiles= ds_auto_slots= ds_auto_ids= ds_missing=
	ds_list=$(LC_ALL=C nmcli -t -f UUID,TYPE c show) || return 1
	# NetworkManager can reorder connections between two reads.
	ds_list=$(printf '%s\n' "$ds_list" | LC_ALL=C sort) || return 1
	while IFS=: read -r ds_u ds_type; do
		[ "$ds_type" = gsm ] || continue
		ds_sim=$(LC_ALL=C nmcli -g gsm.sim-id c show uuid "$ds_u") || return 1
		[ -n "$ds_sim" ] || continue
		ds_ac=$(LC_ALL=C nmcli -g connection.autoconnect c show uuid "$ds_u") || return 1
		case "$ds_ac" in
		yes) ds_auto_ids="$ds_auto_ids $(data_sim_hash "$ds_sim")" ;;
		no) ;;
		*) return 1 ;;
		esac
		case "$ds_sim" in
		"$icc1") ds_s=1 ds_dev=$dev1 ;;
		"$icc2") ds_s=2 ds_dev=$dev2 ;;
		*) ds_missing="$ds_missing $ds_u"; continue ;;
		esac
		[ "$ds_ac" = no ] || ds_auto_slots=$ds_auto_slots$ds_s
		ds_di=$(LC_ALL=C nmcli -g gsm.device-id c show uuid "$ds_u") || return 1
		ds_bind=old:$ds_di
		if [ "$ds_di" = "$ds_dev" ] || [ -z "$ds_dev" ]; then ds_bind=ok; fi
		ds_profiles="$ds_profiles
$ds_u $ds_s $ds_bind $ds_ac"
	done <<EOT
$ds_list
EOT
}

# slot of the card with an active connection
data_sim_active_slot() {
	ds_active=$(LC_ALL=C nmcli -t -f UUID,TYPE c show --active) || return 1
	while read -r ds_u ds_s ds_bind ds_ac; do
		[ -n "$ds_u" ] || continue
		case "$ds_active" in *"$ds_u:gsm"*) echo "$ds_s"; return 0 ;; esac
	done <<EOT
$ds_profiles
EOT
}
# slot of the card whose automatic profile was connected last
data_sim_recent_slot() {
	ds_recent= ds_time=0
	while read -r ds_u ds_s ds_bind ds_ac; do
		[ "$ds_ac" = yes ] || continue
		ds_t=$(LC_ALL=C nmcli -g connection.timestamp c show uuid "$ds_u") || return 1
		case "$ds_t" in ""|*[!0-9]*) continue ;; esac
		[ "$ds_t" -le "$ds_time" ] || ds_time=$ds_t ds_recent=$ds_s
	done <<EOT
$ds_profiles
EOT
	echo "$ds_recent"
}

data_sim_unchanged() {
	ds_before="$ds_profiles|$ds_auto_ids"
	data_sim_read && [ "$ds_before" = "$ds_profiles|$ds_auto_ids" ]
}

# data_profile: the profile that connects in slot data_slot; empty when that is open or mobile data is off
data_sim_choose_profile() {
	data_profile= ds_own= ds_on=
	while read -r ds_u ds_s ds_bind ds_ac; do
		[ "$ds_s" = "$data_slot" ] || continue
		ds_own="${ds_own:+$ds_own }$ds_u"
		[ "$ds_ac" != yes ] || ds_on="${ds_on:+$ds_on }$ds_u"
	done <<EOT
$ds_profiles
EOT
	case "$data_action" in
	on)
		if [ -n "$1" ]; then
			case " $ds_own " in *" $1 "*) data_profile=$1; return 0 ;; esac
			data_sim_error "the profile does not belong to the card in slot $data_slot"; return 1
		fi
		data_profile=${ds_on:-$ds_own}
		case "$data_profile" in
		*" "*|"") data_sim_error "no unambiguous data profile in slot $data_slot"; return 1 ;;
		esac ;;
	keep) case "$ds_on" in *" "*) ;; *) data_profile=$ds_on ;; esac ;;
	esac
}

data_sim_decide() {
	data_slot= data_action= data_profile= ds_restore_auto= ds_restore_bind= ds_restore_up= ds_enabled=
	case "$1" in
	12) [ -n "$icc1" ] && [ -n "$icc2" ] && [ "$icc1" != "$icc2" ] || return 2 ;;
	1) [ -n "$icc1" ] || return 2; icc2= ;;
	2) [ -n "$icc2" ] || return 2; icc1= ;;
	0) icc1= icc2= ;;
	*) return 2 ;;
	esac
	ds_slots=$1
	ds_id1=$(data_sim_hash "$icc1") ds_id2=$(data_sim_hash "$icc2")
	data_sim_read || return 1
	ds_chosen=$(data_sim_saved data_sim) ds_last=$(data_sim_saved last) ds_off=$(data_sim_saved off)
	[ -z "${data_sim_forget:-}" ] || ds_chosen=

	# Mobile data switched on for another card since the last run: that is the new choice. An inserted card counts
	# before a missing one, two of the same kind are no choice.
	if [ -z "${data_sim_forget:-}" ]; then
		ds_new= ds_new_here=
		for ds_id in $ds_off; do
			case " $ds_auto_ids " in *" $ds_id "*) ;; *) continue ;; esac
			ds_new="${ds_new:+$ds_new }$ds_id"
			[ -z "$(data_sim_slot_of "$ds_id")" ] || ds_new_here="${ds_new_here:+$ds_new_here }$ds_id"
		done
		ds_new=${ds_new_here:-$ds_new}
		case "$ds_new" in ""|*" "*) ;; *) ds_chosen=$ds_new ;; esac
	fi

	data_slot=$(data_sim_slot_of "$ds_chosen")
	data_action=keep
	if [ -z "$data_slot" ]; then
		[ -z "$ds_last" ] || [ -n "$(data_sim_slot_of "$ds_last")" ] || data_action=off
		case "$1" in
		0) data_slot=$2 data_action=off ;;
		1|2)
			# A single card is a stand-in, the chosen card stays remembered.
			data_slot=$1
			[ -n "$ds_chosen${data_sim_forget:-}" ] || ds_chosen=$(data_sim_id "$1") ;;
		12)
			# Nothing remembered yet: the card that connects by itself is the data SIM.
			if [ -z "$ds_chosen$ds_last${data_sim_forget:-}" ]; then
				case "$ds_auto_slots" in
				*1*2*|*2*1*)
					data_slot=$(data_sim_active_slot)
					[ -n "$data_slot" ] || data_slot=$(data_sim_recent_slot) ;;
				*1*) data_slot=1 ;;
				*2*) data_slot=2 ;;
				esac
			fi
			data_slot=${data_slot:-$2}
			[ -n "$ds_chosen" ] || ds_chosen=$(data_sim_id "$data_slot") ;;
		esac
	fi
	if [ "$3" = on ]; then
		case "$1" in *"$4"*) ;; *) return 1 ;; esac
		data_slot=$4 data_action=on ds_chosen=$(data_sim_id "$4")
	fi
	data_sim_choose_profile "${5:-}"
}

data_sim_apply() {
	data_sim_unchanged || { data_sim_error "the profiles changed since the decision"; return 2; }
	while read -r ds_u ds_s ds_bind ds_ac; do
		[ -n "$ds_u" ] || continue
		case "$data_action" in
		on) [ "$ds_u" = "$data_profile" ] && ds_disable= || ds_disable=1 ;;
		keep) [ "$ds_s" = "$data_slot" ] && ds_disable= || ds_disable=1 ;;
		*) ds_disable=1 ;;
		esac
		if [ "$ds_ac" = yes ] && [ -n "$ds_disable" ]; then
			nmcli c modify uuid "$ds_u" connection.autoconnect no || return 1
			ds_restore_auto="$ds_restore_auto $ds_u"
		fi
		if [ "$ds_bind" != ok ]; then
			case "$ds_s" in 1) ds_dev=$dev1 ;; 2) ds_dev=$dev2 ;; esac
			nmcli c modify uuid "$ds_u" gsm.device-id "$ds_dev" || return 1
			ds_restore_bind="$ds_restore_bind
$ds_u $ds_bind"
		fi
	done <<EOT
$ds_profiles
EOT
	if [ "$data_action" = on ]; then
		case " $ds_on " in
		*" $data_profile "*) ;;
		*) nmcli c modify uuid "$data_profile" connection.autoconnect yes || return 1
		   ds_enabled=$data_profile ;;
		esac
	fi
	data_sim_disconnect
	return 0
}
# Switching off the automatic connection does not end a running one, and with one data path the card of the data SIM
# cannot connect as long as the other one is.
data_sim_disconnect() {
	data_sim_pending= ds_ended=$(cat "$DATA_SIM_ENDED" 2>/dev/null) || ds_ended=
	ds_active=$(LC_ALL=C nmcli -t -f UUID,TYPE c show --active) || return 0
	# The card of these is not inserted: they run with the other one.
	for ds_u in $ds_missing; do
		case "$ds_active" in *"$ds_u:gsm"*) data_sim_end "$ds_u" ;; esac
	done
	while read -r ds_u ds_s ds_bind ds_ac; do
		[ -n "$ds_u" ] || continue
		case "$ds_active" in *"$ds_u:gsm"*) ;; *) continue ;; esac
		# The one of the data SIM stays, unless it was bound to another slot just now: it may run there.
		[ "$ds_s" != "$data_slot" ] || [ "$data_action" = off ] || [ "$ds_bind" != ok ] || continue
		data_sim_end "$ds_u"
	done <<EOT
$ds_profiles
EOT
	data_sim_reconnect
}
data_sim_end() {
	nmcli -w 10 c down uuid "$1" >/dev/null 2>&1 || { data_sim_error "connection $1 not ended"; return 0; }
	ds_restore_up="$ds_restore_up $1"
	case " $ds_ended " in *" $1 "*) ;; *) ds_ended="${ds_ended:+$ds_ended }$1" ;; esac
}
# NetworkManager does not connect a profile by itself any more once it was ended on request, also with a new modem
# object, until somebody asks for it. So the rules ask for what they ended when its card is the data SIM.
data_sim_reconnect() {
	[ -n "$ds_ended" ] || return 0
	ds_active=$(LC_ALL=C nmcli -t -f UUID,TYPE c show --active) || return 0
	ds_left=
	for ds_u in $ds_ended; do
		case " $ds_missing " in *" $ds_u "*) ds_left="${ds_left:+$ds_left }$ds_u"; continue ;; esac
		[ "$ds_u" = "$data_profile" ] || continue
		case "$ds_active" in *"$ds_u:gsm"*) continue ;; esac
		nmcli -w 0 c up uuid "$ds_u" >/dev/null 2>&1 || data_sim_pending=1 ds_left="${ds_left:+$ds_left }$ds_u"
	done
	mkdir -p "$(dirname "$DATA_SIM_ENDED")" && printf '%s\n' "$ds_left" > "$DATA_SIM_ENDED" ||
		data_sim_error "ended connections not remembered"
}

data_sim_undo() {
	if [ -n "${ds_enabled:-}" ]; then
		nmcli c modify uuid "$ds_enabled" connection.autoconnect no || data_sim_error "autoconnect not switched off"
	fi
	while read -r ds_u ds_bind; do
		[ -n "$ds_u" ] || continue
		nmcli c modify uuid "$ds_u" gsm.device-id "${ds_bind#old:}" || data_sim_error "device binding not restored"
	done <<EOT
${ds_restore_bind:-}
EOT
	for ds_u in ${ds_restore_auto:-}; do
		nmcli c modify uuid "$ds_u" connection.autoconnect yes || data_sim_error "autoconnect not restored"
	done
	for ds_u in ${ds_restore_up:-}; do
		nmcli -w 0 c up uuid "$ds_u" >/dev/null 2>&1 && continue
		# requested by the next run
		mkdir -p "$(dirname "$DATA_SIM_ENDED")" && echo "$ds_u" >> "$DATA_SIM_ENDED" ||
			data_sim_error "connection $ds_u not restored"
	done
	data_sim_done
}
data_sim_done() { ds_enabled= ds_restore_bind= ds_restore_auto= ds_restore_up=; }

data_sim_save() {
	[ "$ds_slots" = 0 ] || ds_last=$(data_sim_id "$data_slot")
	ds_new_off=
	for ds_id in $ds_off $ds_id1 $ds_id2; do
		[ "$ds_id" != "$ds_chosen" ] || continue
		case " $ds_new_off " in *" $ds_id "*) continue ;; esac
		# Inserted cards as data_sim_apply left them: only the one in data_slot can connect by itself.
		ds_s=$(data_sim_slot_of "$ds_id")
		if [ -z "$ds_s" ] || { [ "$ds_s" = "$data_slot" ] && [ "$data_action" = keep ]; }; then
			case " $ds_auto_ids " in *" $ds_id "*) continue ;; esac
		fi
		ds_new_off="${ds_new_off:+$ds_new_off }$ds_id"
	done
	ds_text="data_sim=$ds_chosen
last=$ds_last
off=$ds_new_off"
	[ "$ds_text" != "$(cat "$DATA_SIM_STATE" 2>/dev/null)" ] || return 0
	(
		umask 077
		mkdir -p "$(dirname "$DATA_SIM_STATE")" && printf '%s\n' "$ds_text" > "$DATA_SIM_STATE.new" &&
			mv "$DATA_SIM_STATE.new" "$DATA_SIM_STATE"
	)
}

# notification to every running user session (org.freedesktop.Notifications)
data_sim_notify() {
	for ds_dir in /run/user/[0-9]*; do
		ds_u=${ds_dir##*/}
		[ "$ds_u" -ge 1000 ] 2>/dev/null && [ -S "$ds_dir/bus" ] || continue
		ds_name=$(id -nu "$ds_u" 2>/dev/null) || continue
		ds_out=$(busctl --machine="$ds_name@.host" --user -- call org.freedesktop.Notifications \
			/org/freedesktop/Notifications org.freedesktop.Notifications Notify 'susssasa{sv}i' "Mobile network" 0 \
			network-mobile-100 "$1" "$2" 0 0 -1 2>&1 >/dev/null) || data_sim_error "notification not delivered: $ds_out"
	done
}
data_sim_notify_change() {
	[ "$ds_slots" != 0 ] && [ "$data_action" = off ] || return 0
	data_sim_notify "Default SIM for mobile data changed" "The previous data card is missing. Mobile data is off."
}

# data_sim_update <slots> [default slot]: the whole run, for devices that need nothing in between. Returns 3 when all is
# written but the data SIM has to be connected by another call.
data_sim_update() {
	# The APN detection adds the profile of a new card about now.
	for ds_try in 1 2 3; do
		data_sim_decide "$1" "${2:-1}" keep || return $?
		ds_rc=0; data_sim_apply || ds_rc=$?
		[ $ds_rc = 2 ] || break
	done
	if [ $ds_rc != 0 ] || ! data_sim_save; then
		data_sim_undo
		return 1
	fi
	data_sim_done
	data_sim_notify_change
	[ -z "$data_sim_pending" ] || return 3
}
