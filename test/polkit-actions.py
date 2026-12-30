#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""polkit-actions.py [ROOT [LIST]]: no password dialog out of nowhere. Every action of the system in ROOT for which polkit
asks the active user needs a place in LIST (default: the one of the system)."""
import fnmatch
import glob
import re
import sys
import xml.etree.ElementTree as ET

root = sys.argv[1].rstrip("/") if len(sys.argv) > 1 else ""
listed = sys.argv[2] if len(sys.argv) > 2 else root + "/usr/share/tuxling/polkit/actions.list"
places = {}
for number, line in enumerate(open(listed), 1):
    words = line.split("#")[0].split()
    if not words:
        continue
    if len(words) != 2 or words[0] not in ("program", "ask", "rule", "hidden", "other") or words[1] in places:
        sys.exit("%s:%d: wrong or twice: %s" % (listed, number, line.strip()))
    places[words[1]] = words[0]

files = glob.glob(root + "/usr/share/polkit-1/actions/*.policy")
asking = set()
for name in files:
    for action in ET.parse(name).getroot().iter("action"):
        default = action.findtext("defaults/allow_active", "no").strip()
        if default.startswith("auth_"):
            asking.add(action.get("id"))
if len(asking) < 20:
    sys.exit("%s: only %d actions found, that is no complete system" % (root or "/", len(asking)))

unknown = sorted(a for a in asking if not any(fnmatch.fnmatchcase(a, p) for p in places))
for action in unknown:
    print("no place in %s: %s" % (listed.rsplit("/", 1)[1], action))
# a rule that nobody reads the list for
rules = open(root + "/usr/share/polkit-1/rules.d/40-tuxling-programs.rules").read()
free = set(re.findall(r'^\t\t"([^"]+)":', rules, re.M))
for action in sorted(free ^ {p for p, place in places.items() if place == "program"}):
    unknown.append(action)
    print("in the list or in the rules only: %s" % action)
print("%d actions ask, %d without a place" % (len(asking), len(unknown)))
sys.exit(1 if unknown else 0)
