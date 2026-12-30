# SPDX-License-Identifier: GPL-2.0-or-later
"""Profile of the device."""

import configparser
import types

PROFILES = ("/usr/share/tuxling/gnss/profile.conf", "/etc/tuxling/gnss.conf")


def load(paths=PROFILES):
    parser = configparser.ConfigParser()
    parser.read_dict({
        "receiver": {"enabled": "yes", "owner": "auto", "qrtr-node": "0", "min-satellites": "4",
                     "linger": "10", "block-files": ""},
        "assistance": {"time": "yes", "position": "yes", "xtra": "yes",
                       "xtra-hosts": "xtracloud.net izatcloud.net"}})
    parser.read(paths)
    receiver, assistance = parser["receiver"], parser["assistance"]
    if receiver["owner"] not in ("auto", "modemmanager", "direct"):
        raise ValueError("receiver/owner must be auto, modemmanager or direct")
    return types.SimpleNamespace(
        enabled=receiver.getboolean("enabled"), owner=receiver["owner"],
        node=receiver.getint("qrtr-node"), min_satellites=receiver.getint("min-satellites"),
        linger=receiver.getfloat("linger"), block_files=receiver["block-files"].split(),
        time=assistance.getboolean("time"), position=assistance.getboolean("position"),
        xtra=assistance.getboolean("xtra"), xtra_hosts=assistance["xtra-hosts"].split())
