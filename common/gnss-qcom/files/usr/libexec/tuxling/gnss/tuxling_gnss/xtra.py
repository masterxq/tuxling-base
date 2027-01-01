# SPDX-License-Identifier: GPL-2.0-or-later
"""Predicted orbits (XTRA): the stored file and its download.

The download runs in a process of its own that has the network but no access to
the modem. It gets the addresses that the modem named through a request file.
"""

import collections
import hashlib
import json
import os
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

from . import assist

MAGIC = b"tuxling-xtra-1"
MIN_SIZE = 1024
MAX_SIZE = 1 << 20
MAX_AGE = 7 * 86400
MIN_INTERVAL = 4 * 3600
TIMEOUT = 20

Orbits = collections.namedtuple("Orbits", "data fetched host digest")


def pack(data, fetched, host):
    header = {"fetched": int(fetched), "host": host, "sha256": hashlib.sha256(data).hexdigest()}
    return MAGIC + b" " + json.dumps(header).encode() + b"\n" + data


def read(path):
    """Return the stored Orbits, or None if there are none or they are damaged."""
    try:
        with open(path, "rb") as file:
            content = file.read(MAX_SIZE + 4096)
        head, _newline, data = content.partition(b"\n")
        magic, _space, header = head.partition(b" ")
        fields = json.loads(header) if magic == MAGIC else {}
        if hashlib.sha256(data).hexdigest() != fields["sha256"]:
            return None
        return Orbits(data, int(fields["fetched"]), str(fields["host"]), fields["sha256"])
    except (OSError, ValueError, KeyError, TypeError):
        return None


def allowed(url, hosts):
    try:
        parts = urllib.parse.urlsplit(url)
        port = parts.port
    except ValueError:
        return False
    host = (parts.hostname or "").lower()
    return (parts.scheme == "https" and port in (None, 443) and parts.username is None and
            any(host == h or host.endswith("." + h) for h in hosts))


def check(data, content_type, limit=MAX_SIZE):
    """Reason why the data cannot be orbit data, or None.

    Only the modem can judge the content; this keeps error pages and torn
    downloads away from it.
    """
    if not MIN_SIZE <= len(data) <= limit:
        return "unusable size"
    if content_type.lower().startswith("text/") or data.lstrip()[:1] in (b"<", b"{"):
        return "a text instead of orbit data"
    if len(set(data)) < 16:
        return "no content"
    return None


class _Redirects(urllib.request.HTTPRedirectHandler):
    def __init__(self, hosts):
        self.hosts = hosts

    def redirect_request(self, request, file, code, message, headers, url):
        if not allowed(url, self.hosts):
            raise urllib.error.URLError("redirect to a server that is not allowed")
        return super().redirect_request(request, file, code, message, headers, url)


def download(url, hosts, limit):
    opener = urllib.request.build_opener(_Redirects(hosts))
    request = urllib.request.Request(url, headers={"User-Agent": "gnss-assistance"})
    with opener.open(request, timeout=TIMEOUT) as answer:
        data = answer.read(limit + 1)
        length = answer.headers.get("Content-Length")
        if length and length.isdigit() and int(length) != len(data):
            raise OSError("incomplete download")
        return data, answer.headers.get("Content-Type", "")


def request_download(path, servers, hosts, max_size):
    """Ask for a download; False if the modem named no usable server."""
    urls = [url for url in servers if allowed(url, hosts)]
    if not urls:
        return False
    content = json.dumps({"servers": urls, "max-size": max_size or MAX_SIZE}).encode()
    assist.write_atomic(path, content, 0o644)
    return True


def fetch(request_path, cache_path, hosts, get=download, now=time.time, log=print):
    """Replace the stored orbits by current ones. Return the exit status."""
    stored = read(cache_path)
    if stored is not None and 0 <= now() - stored.fetched < MIN_INTERVAL:
        log("the stored orbit data are recent, no download")
        return 0
    try:
        with open(request_path, "rb") as file:
            wanted = json.loads(file.read(65536))
        urls = [str(url) for url in wanted["servers"]][:8]
        limit = min(int(wanted["max-size"]), MAX_SIZE)
    except (OSError, ValueError, KeyError, TypeError):
        log("no valid request")
        return 1
    for url in urls:
        if not allowed(url, hosts):
            continue
        host = urllib.parse.urlsplit(url).hostname
        try:
            data, content_type = get(url, hosts, limit)
        except (OSError, ValueError) as error:
            log("%s: %s" % (host, getattr(error, "reason", None) or error))
            continue
        problem = check(data, content_type, limit)
        if problem:
            log("%s: %s" % (host, problem))
            continue
        assist.write_atomic(cache_path, pack(data, now(), host), 0o644)
        log("%d bytes of orbit data from %s" % (len(data), host))
        return 0
    return 1


def main():
    from . import config
    settings = config.load()
    if not (settings.enabled and settings.xtra):
        return 0
    return fetch(os.environ["XTRA_REQUEST"],
                 os.path.join(os.environ["CACHE_DIRECTORY"], "xtra"), settings.xtra_hosts)


if __name__ == "__main__":
    sys.exit(main())
