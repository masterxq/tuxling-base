#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Short verdict from the data of alltag-waechter.py: is this state fit for everyday use?

  alltag-auswertung.py [-s HOURS] [-v] [DATA]      (DATA default /var/lib/alltag-waechter)

Prints the observed state, the sleep statistics, one line per fault class (OK / HINWEIS / FEHLER with count and
the first example) and the verdict. -v lists every finding."""

import argparse
import json
import os
import time

CLASSES = [
    ("reset", "Resets und Hänger"),
    ("absturz", "Abstürze (Programme, Kernel)"),
    ("wach", "Wachbleiben ohne benannten Grund"),
    ("abbruch", "Abgebrochener Schlaf"),
    ("anzeige", "Anzeige an ohne Nutzer-/Anrufgrund"),
    ("weckart", "Weckart unbekannt oder falsch"),
    ("ausfall", "Ausfall nach dem Aufwachen"),
    ("akku", "Ladezustand und Akkuanzeige"),
    ("fehler", "Fehlermeldungen (nur Hinweis)"),
]
MIN_HOURS = 4


def load(data, name):
    res = []
    for f in (name + ".1", name):
        try:
            with open(os.path.join(data, f)) as fh:
                for line in fh:
                    try:
                        res.append(json.loads(line))
                    except ValueError:
                        pass
        except OSError:
            pass
    return res


def hour_start(h):
    return time.mktime(time.strptime(h, "%Y-%m-%d %H"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-s", type=float, help="only the last HOURS")
    ap.add_argument("-v", action="store_true")
    ap.add_argument("data", nargs="?", default="/var/lib/alltag-waechter")
    a = ap.parse_args()
    now = time.time()
    since = now - a.s * 3600 if a.s else 0

    events = [e for e in load(a.data, "events.jsonl") if e["t"] >= since]
    hours = load(a.data, "stunden.jsonl")
    try:
        with open(os.path.join(a.data, "stunde-aktuell.json")) as f:
            cur = json.load(f)
        if not hours or hours[-1]["stunde"] != cur["stunde"] or hours[-1].get("boot") != cur.get("boot"):
            hours.append(cur)
    except (OSError, ValueError):
        pass
    hours = [h for h in hours if hour_start(h["stunde"]) + 3600 > since]
    samples = [p for p in load(a.data, "proben.jsonl") if p["t"] >= since]
    starts = [e for e in events if e["klasse"] == "info" and e["text"] == "start"]
    allstarts = [e for e in load(a.data, "events.jsonl") if e["klasse"] == "info" and e["text"] == "start"]

    if not events and not hours:
        print("keine Daten in", a.data)
        return 2
    first = min([e["t"] for e in events] + [max(hour_start(h["stunde"]), since) for h in hours])
    span = (now - first) / 3600
    print("Alltagswächter: %s .. %s (%.1f h), Starts des Wächters: %d" % (
        time.strftime("%d.%m. %H:%M", time.localtime(first)), time.strftime("%d.%m. %H:%M", time.localtime(now)),
        span, len(starts)))
    last = (starts or allstarts or [None])[-1]
    if last:
        d = last.get("daten", {})
        pk = {p.split()[0]: p.split()[1] for p in d.get("pakete", []) if " " in p}
        print("Stand: Kernel %s (%s); powerdevil %s, lull %s, sigmo %s, plasma-mobile %s" % (
            d.get("kernel"), (d.get("build") or "")[:40], pk.get("powerdevil", "-"), pk.get("lull", "-"),
            pk.get("sigmo", "-"), pk.get("plasma-mobile", "-")))

    # sleep statistics from the hourly summaries
    z = sum(h["zyklen"] for h in hours)
    sleep_s = sum(h["schlaf_ms"] for h in hours) / 1000
    obs_s = max(1.0, sum(3600 for _ in hours))
    if hours:
        obs_s = max(1.0, (now - max(hour_start(hours[0]["stunde"]), since)))
    ktyp, pd, quellen, aktiv = {}, {}, {}, {}
    for h in hours:
        for k, v in h["ktyp"].items():
            ktyp[k] = ktyp.get(k, 0) + v
        for k, v in h["pd"].items():
            pd[k] = pd.get(k, 0) + v
        for k, v in h["quellen"].items():
            q = quellen.setdefault(k, [0, 0, 0, 0])
            for i in range(4):
                q[i] += v[i]
        for k, v in h["aktiv_vorher"].items():
            aktiv[k] = aktiv.get(k, 0) + v
    kabel = sum(h.get("kabel_s", 0) for h in hours)
    disp = sum(h.get("anzeige_an_s", 0) for h in hours)
    uah = sum(h["uAh_schlaf"] for h in hours)
    print("Schlaf: %d Zyklen, %.0f %% der Zeit im Schlaf, %.0f Wecken/h; Anzeige an %.0f %%, Kabel %.0f %% der Wachzeit"
          % (z, 100 * sleep_s / obs_s, z / (obs_s / 3600), 100 * disp / max(1, obs_s - sleep_s),
             100 * kabel / max(1, obs_s - sleep_s)))
    if ktyp:
        print("  Weckart (Kernel):", ", ".join("%s %d" % kv for kv in sorted(ktyp.items(), key=lambda x: -x[1])))
        print("  PowerDevil nach dem Wecken:", ", ".join("%s %d" % kv for kv in sorted(pd.items(), key=lambda x: -x[1])))
    if sleep_s > 0 and uah:
        print("  Schlafstrom (Gauge): %.1f mA im Mittel" % (-uah * 3.6 / sleep_s))
    if aktiv:
        print("  Weckquellen aktiv beim Einschlafen:", ", ".join(
            "%s %d (%.0f %%)" % (k, v, 100 * v / max(1, z)) for k, v in sorted(aktiv.items(), key=lambda x: -x[1])[:6]))
    if quellen:
        print("  Weckquellen aktive Zeit (s, davon im Übergang):", ", ".join(
            "%s %.0f/%.0f" % (k, v[1] / 1000, v[3] / 1000)
            for k, v in sorted(quellen.items(), key=lambda x: -x[1][1])[:6]))
    if samples:
        s0, s1 = samples[0], samples[-1]
        print("  Akku: %d %% (%s) -> %d %% (%s), Kabel %s" % (s0["cap"], s0["status"], s1["cap"], s1["status"],
                                                            "an" if s1.get("kabel") else "aus"))

    print()
    verdict = []
    for cls, title in CLASSES:
        ev = [e for e in events if e["klasse"] == cls]
        err = [e for e in ev if e["schwere"] == "fehler"]
        hint = [e for e in ev if e["schwere"] == "hinweis"]
        hint_n = {}
        for e in hint:
            hint_n[e["text"]] = max(hint_n.get(e["text"], 0), e.get("n", 1))
        if err:
            mark = "FEHLER "
            if cls != "fehler":
                verdict.append("%s %d" % (title, len(err)))
            ex = err[0]
        elif hint:
            mark = "HINWEIS"
            ex = hint[0]
        else:
            mark = "OK     "
            ex = None
        n = len(err) if err else sum(hint_n.values())
        line = "%s %-36s %4d" % (mark, title, n)
        if ex:
            line += "  %s %s" % (ex["zeit"][11:19], ex["text"][:90])
        print(line)
        if a.v or (err and cls in ("reset", "absturz", "wach", "anzeige", "weckart", "ausfall", "akku")):
            seen = set()
            for e in (err if not a.v else ev):
                if e["text"] in seen and not a.v:
                    continue
                seen.add(e["text"])
                extra = e.get("daten", {})
                keep = {k: extra[k] for k in ("ort", "wdt_status", "watchdog_bootstatus", "startupmode", "dauer_s",
                                              "halter", "wert", "s_nach_resume", "verbraucher", "zyklus", "pd_grund",
                                              "gruende", "wann", "absturz") if k in extra}
                print("          %s %s %s" % (e["zeit"][5:19], e["text"][:100],
                                              json.dumps(keep, ensure_ascii=False) if keep else ""))
    print()
    if span < MIN_HOURS:
        print("Urteil: zu kurz beobachtet (%.1f h < %d h)%s" % (span, MIN_HOURS,
                                                               "; Fehler: " + ", ".join(verdict) if verdict else ""))
        return 1
    if verdict:
        print("Urteil: NICHT alltagstauglich (" + ", ".join(verdict) + ")")
        return 1
    print("Urteil: alltagstauglich (%.1f h ohne Fehler)" % span)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
