# SPDX-License-Identifier: GPL-2.0-or-later
"""Profile of the device."""

import configparser
import types
import re
from pathlib import Path


def profiles(root=Path("/usr/share/tuxling/gnss"), compatible=Path("/proc/device-tree/compatible")):
    """Apply the most specific board profile, then the administrator's changes."""
    yield root / "profile.conf"
    try:
        names = compatible.read_bytes().split(b"\0")
    except OSError:
        names = []
    for name in names:
        if re.fullmatch(rb"[A-Za-z0-9][A-Za-z0-9,._+-]*", name):
            path = root / (name.decode("ascii") + ".conf")
            if path.is_file():
                yield path
                break
    yield Path("/etc/tuxling/gnss.conf")


def load(paths=None):
    parser = configparser.ConfigParser()
    parser.read_dict({
        "receiver": {"enabled": "yes", "owner": "auto", "qrtr-node": "0", "min-satellites": "4",
                     "linger": "10", "block-files": ""},
        "assistance": {"time": "yes", "position": "yes", "xtra": "yes",
                       "xtra-hosts": "xtracloud.net izatcloud.net"}})
    parser.read(profiles() if paths is None else paths)
    receiver, assistance = parser["receiver"], parser["assistance"]
    if receiver["owner"] not in ("auto", "modemmanager", "direct"):
        raise ValueError("receiver/owner must be auto, modemmanager or direct")
    return types.SimpleNamespace(
        enabled=receiver.getboolean("enabled"), owner=receiver["owner"],
        node=receiver.getint("qrtr-node"), min_satellites=receiver.getint("min-satellites"),
        linger=receiver.getfloat("linger"), block_files=receiver["block-files"].split(),
        time=assistance.getboolean("time"), position=assistance.getboolean("position"),
        xtra=assistance.getboolean("xtra"), xtra_hosts=assistance["xtra-hosts"].split())
