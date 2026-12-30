# SPDX-License-Identifier: GPL-2.0-or-later
"""NMEA sentences: check, assemble per epoch, count the satellites per system."""

import collections

from . import loc

MAX_LENGTH = 127
HOLD = 0.25          # seconds an epoch collects the sentences of all systems and its error estimate
DAY_MS = 86400000

TALKERS = {"GP": "GPS", "GL": "GLONASS", "GA": "Galileo", "GB": "BeiDou", "BD": "BeiDou",
           "GQ": "QZSS", "QZ": "QZSS", "GI": "NavIC"}
SYSTEM_IDS = {"1": "GPS", "2": "GLONASS", "3": "Galileo", "4": "BeiDou", "5": "QZSS", "6": "NavIC"}


def checksum(body):
    value = 0
    for char in body:
        value ^= ord(char)
    return "%02X" % value


def sentence(body):
    return "$%s*%s" % (body, checksum(body))


def split(line):
    """Fields of a valid sentence, otherwise None."""
    if not line.startswith("$") or len(line) > MAX_LENGTH - 2 or not line.isascii():
        return None
    body, star, value = line[1:].partition("*")
    if not star or value.upper() != checksum(body) or not body.isprintable():
        return None
    fields = body.split(",")
    return fields if len(fields[0]) >= 5 else None


def day_ms(text):
    """Time of day of an NMEA time field in ms, or None."""
    try:
        if len(text) < 6 or not text[:6].isdigit():
            return None
        return (int(text[:2]) * 3600 + int(text[2:4]) * 60) * 1000 + round(float(text[4:]) * 1000)
    except ValueError:
        return None


def same_epoch(utc_ms, time_of_day):
    distance = abs(utc_ms % DAY_MS - time_of_day)
    return min(distance, DAY_MS - distance) < 500


def _degrees(value, side, digits):
    degrees = int(value[:digits]) + float(value[digits:]) / 60
    return -degrees if side in "SW" else degrees


def gga_report(fields):
    """Report from a GGA with a fix, without time and error; None if damaged."""
    try:
        latitude, longitude = _degrees(fields[2], fields[3], 2), _degrees(fields[4], fields[5], 3)
        satellites = int(fields[7])
    except (ValueError, IndexError):
        return None
    if not (abs(latitude) <= 90 and abs(longitude) <= 180):
        return None
    return loc.Report(None, latitude, longitude, None, satellites, None)


def gst(time_text, error):
    """Error estimate of the receiver; GeoClue takes the accuracy in metres from it."""
    return sentence("GNGST,%s,,,,,%.2f,%.2f," % (time_text, max(error[0], 0.1), max(error[1], 0.1)))


class Epoch:
    def __init__(self, deadline):
        self.deadline = deadline
        self.gga = {}           # talker -> (line, fields)
        self.rmc = {}


def has_fix(fields):
    if fields[0][-3:] == "GGA":
        return len(fields) > 7 and fields[6] not in ("", "0")
    return len(fields) > 2 and fields[2] == "A"


def satellites_used(fields):
    return int(fields[7]) if len(fields) > 7 and fields[7].isdigit() else 0


class Assembler:
    """Gives out one position per epoch, with the error estimate in front of it.

    A receiver for several systems sends a GGA and an RMC per system, each with
    the satellites of that system only. A reader that takes the last sentence
    would mix them, so one GGA and the RMC that belongs to it are chosen.

    Only a position that the receiver got from satellites passes: the modem can
    return an injected position as a fix.
    """

    def __init__(self, output, min_satellites=4, on_fix=lambda report: None):
        self.output = output
        self.min_satellites = min_satellites
        self.on_fix = on_fix
        # For the status: numbers and names only, never a position.
        self.epochs = collections.Counter()
        self.reasons = collections.Counter()
        self.values = collections.Counter()
        self._epochs = collections.OrderedDict()
        self._done = collections.OrderedDict()      # time of day -> error estimate was missing
        self._reports = collections.deque(maxlen=4)

    def feed(self, line, now):
        fields = split(line)
        if fields is None:
            return
        kind = fields[0][-3:]
        if kind == "GST":
            return
        if kind not in ("GGA", "RMC"):
            self.output(line)
            return
        time_of_day = day_ms(fields[1])
        if time_of_day is None:
            if not has_fix(fields):
                self.output(line)
            return
        if time_of_day in self._done:
            return
        epoch = self._epochs.setdefault(time_of_day, Epoch(now + HOLD))
        (epoch.gga if kind == "GGA" else epoch.rmc)[fields[0][:-3]] = (line, fields)

    def report(self, report, now):
        self._reports.append(report)
        for time_of_day, missing in self._done.items():
            if missing and same_epoch(report.utc_ms, time_of_day):
                self._done[time_of_day] = False
                self.reasons["report-late"] += 1

    def next_deadline(self):
        return min((e.deadline for e in self._epochs.values()), default=None)

    def flush(self, now):
        for time_of_day, epoch in list(self._epochs.items()):
            if now < epoch.deadline:
                continue
            report = next((r for r in reversed(self._reports)
                           if same_epoch(r.utc_ms, time_of_day)), None)
            gga, rmc, reason = self._choose(epoch, report)
            del self._epochs[time_of_day]
            missing = self._emit(epoch, report, gga, rmc, reason)
            self._done[time_of_day] = missing
            if len(self._done) > 8:
                self._done.popitem(last=False)

    def _choose(self, epoch, report):
        """(GGA, RMC, reason for a rejection)."""
        fixes = [g for g in epoch.gga.values() if has_fix(g[1])]
        if not fixes:
            return None, None, "no-gga"
        # Quality 6 is an estimate without a measurement.
        fixes = [g for g in fixes if g[1][6] != "6"]
        if not fixes:
            return None, None, "estimated"
        fixes = [g for g in fixes if gga_report(g[1]) is not None]
        if not fixes:
            return None, None, "damaged-gga"
        gga = max(fixes, key=lambda g: satellites_used(g[1]))
        if report is not None and report.technology is not None and \
                not report.technology & loc.TECHNOLOGY_SATELLITE:
            return None, None, "report-not-from-satellites"
        # The report counts the satellites of all systems, a GGA perhaps those of its own.
        if report is not None and report.satellites is not None:
            if report.satellites < self.min_satellites:
                return None, None, "report-few-satellites"
        elif satellites_used(gga[1]) < self.min_satellites:
            return None, None, "gga-few-satellites"
        talker = gga[1][0][:-3]
        rmc = epoch.rmc.get(talker) or epoch.rmc.get("GN")
        if rmc is None and talker == "GN" and len(epoch.rmc) == 1:
            rmc = next(iter(epoch.rmc.values()))
        return gga, rmc if rmc and has_fix(rmc[1]) else None, None

    def _emit(self, epoch, report, gga, rmc, reason):
        """Give the epoch out; True if only the report for it was missing."""
        if not any(has_fix(s[1]) for s in (*epoch.gga.values(), *epoch.rmc.values())):
            self.epochs["no-fix"] += 1
            for sentences in (epoch.gga, epoch.rmc):
                for line, _fields in list(sentences.values())[:1]:
                    self.output(line)
            return False
        self._count(epoch, report)
        if reason:
            self.epochs["rejected"] += 1
            self.reasons[reason] += 1
            return False
        if report is not None and report.error is not None:
            self.epochs["with-error"] += 1
            self.output(gst(gga[1][1], report.error))
        else:
            self.epochs["without-error"] += 1
            self.reasons["no-report" if report is None else "report-without-error"] += 1
        self.output(gga[0])
        if rmc is not None:
            self.output(rmc[0])
        found = report or gga_report(gga[1])
        if found.satellites is None:
            found = found._replace(satellites=satellites_used(gga[1]))
        self.on_fix(found)
        return report is None

    def _count(self, epoch, report):
        names = ["%s quality=%s satellites=%d" % (f[0], f[6][:2], satellites_used(f))
                 for _line, f in epoch.gga.values() if len(f) > 6]
        names += ["%s status=%s" % (f[0], f[2][:1]) for _line, f in epoch.rmc.values() if len(f) > 2]
        if report is not None:
            names.append("report technology=%s satellites=%s" % (report.technology, report.satellites))
        for name in names:
            if name in self.values or len(self.values) < 64:
                self.values[name] += 1


class Satellites:
    """Satellites in view, received and used in the fix, separately per system."""

    def __init__(self):
        self.visible = {}
        self.used = {}
        self._groups = {}

    @staticmethod
    def system(talker, number):
        if talker == "PQ":           # BeiDou and QZSS share this talker
            return "QZSS" if 193 <= number <= 199 else "BeiDou"
        if talker in ("GP", "GN"):
            if 33 <= number <= 64:
                return "SBAS"
            if 65 <= number <= 96:
                return "GLONASS"
            if 193 <= number <= 199:
                return "QZSS"
            return "GPS" if number <= 32 else "unknown"
        return TALKERS.get(talker, "unknown")

    def feed(self, line):
        fields = split(line)
        if fields is None:
            return
        kind, talker = fields[0][-3:], fields[0][:2]
        if kind == "GSV":
            self._gsv(talker, fields)
        elif kind == "GSA":
            self._gsa(talker, fields)

    def _gsv(self, talker, fields):
        if len(fields) < 4 or not (fields[1].isdigit() and fields[2].isdigit()):
            return
        # A signal id follows the groups of four in newer versions of the standard.
        signal = fields[-1] if len(fields) % 4 == 1 else ""
        group = self._groups.setdefault((talker, signal), {})
        if fields[2] == "1":
            group.clear()
        for at in range(4, len(fields) - 3, 4):
            if fields[at].isdigit():
                snr = fields[at + 3]
                group[int(fields[at])] = snr.isdigit() and int(snr) > 0
        if fields[1] != fields[2]:
            return
        merged = {}
        for (name, _signal), numbers in self._groups.items():
            for number, received in numbers.items():
                merged[(name, number)] = merged.get((name, number), False) or received
        self.visible = {}
        for (name, number), received in merged.items():
            entry = self.visible.setdefault(self.system(name, number), {"visible": 0, "received": 0})
            entry["visible"] += 1
            entry["received"] += received

    def _gsa(self, talker, fields):
        if len(fields) < 18:
            return
        numbers = {int(f) for f in fields[3:15] if f.isdigit()}
        name = SYSTEM_IDS.get(fields[18]) if len(fields) > 18 else TALKERS.get(talker) if talker != "GP" else None
        if name:
            self.used[name] = len(numbers)
            return
        counts = collections.Counter(self.system(talker, n) for n in numbers)
        for known in ("GPS", "GLONASS", "SBAS", "QZSS", "BeiDou") if talker in ("GN", "GP") else ():
            if talker == "GP" or known in counts:
                self.used[known] = counts.get(known, 0)
        if talker == "PQ":
            for known in ("BeiDou", "QZSS"):
                self.used[known] = counts.get(known, 0)
