#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Everyday watcher: runs on the phone as root (tuxling-alltag-waechter.service), only observes.

It follows the journal, the input devices, the display state, the wakeup sources and the battery, and records the
faults of everyday use in DATA (default /var/lib/alltag-waechter):
  events.jsonl   one finding per line: time, class, severity, text, data
  zyklen.jsonl   one sleep cycle per line: entry, resume, wake interrupt, kernel and PowerDevil view, wakeup sources
  proben.jsonl   battery and display samples
  spur.log       the relevant journal lines (suspend path, wake state, lull, failures)
  resets/<boot>/ traces of an unclean end of the previous boot (pstore, end of its journal, boot loader status)
  abstuerze/     the journal lines around a crash (kernel oops/BUG/panic, a program that crashed)
Classes: reset, absturz (a program or the kernel crashed, a main process restarted), wach (awake without a named reason), abbruch (aborted suspend), anzeige (display on without input,
call or alarm), weckart (unknown or wrongly classified wakeup), ausfall (service or driver lost after a resume),
akku (charge level and its display), eingabe (a swipe from the top edge that did not open the action drawer), fehler (kernel and service error messages), info.
Device values come from /usr/share/tuxling/default/tuxling-alltag of the device package, overridden by
/etc/default/tuxling-alltag (lines KEY=VALUE, shell quoting):
  IRQ_<type>=<regex>  wakeup interrupt classes in file order, the first match wins (type: network, telephony,
                      modem_wdt, pmic, powermanagement, biometric, input, timer; "_" stands for "-")
  PMIC_KEYS           input device whose key press tells an input wakeup from a timer on a "pmic" interrupt
  PROCESSES           further processes the health check watches (process names, separated by spaces)
  PACKAGES            further packages named at the start ({release} = running kernel release)
  SOUND_CARD          text in /proc/asound/cards that marks the sound card of the device
  BATTERY             power supply of the battery (default: the first one of type Battery)
  MOTO_BOOTLOG        "<address> <size>" of the boot loader log of Motorola devices in physical memory (watchdog
                      status per boot); without it the watchdog bootstatus of the kernel decides
Only the Python standard library. Evaluation: alltag-auswertung.py."""

import fcntl
import glob
import json
import os
import pwd
import queue
import re
import select
import shlex
import signal
import struct
import subprocess
import sys
import threading
import time

DATA = os.environ.get("WAECHTER_DATA", "/var/lib/alltag-waechter")
ROTATE = 4 << 20
USER = "mobian"

# limits, seconds of awake time
DARK_WAKE_LIMIT = 60        # dark wakeup: the longest consumer of PowerDevil is 30 s
DARK_IDLE_LIMIT = 240       # dark after the display went off: 180 s on battery, AC 300 s (added below)
HOLDER_LIMIT = 900          # a named holder keeping the display-off system awake this long is a fault
DISPLAY_IDLE_LIMIT = 900    # display on without input this long
CHECK_EVERY = 60            # health check interval while awake
INPUT_BEFORE = 3.0          # input this close before the display turned on explains it
DRAWER_AFTER = (0.3, 1.0)   # the action drawer is asked this long after a swipe from the top edge

WINDOW_SCRIPT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fenster.js")     # run by KWin

DEVICE_FILES = ["/usr/share/tuxling/default/tuxling-alltag", "/etc/default/tuxling-alltag"]


def device_values(files=DEVICE_FILES):
    """KEY=VALUE lines of the device files in order (later files override, IRQ_ keys keep their first position)."""
    vals = {}
    for path in files:
        try:
            with open(path) as f:
                lines = f.read().splitlines()
        except OSError:
            continue
        for line in lines:
            m = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]*)=(.*)$", line)
            if not m:
                continue
            try:
                v = shlex.split(m.group(2), comments=True)
            except ValueError:
                continue
            vals[m.group(1)] = v[0] if v else ""
    return vals


DEVICE = device_values()
IRQ_TYPES = [(re.compile(v), k[4:].replace("_", "-")) for k, v in DEVICE.items() if k.startswith("IRQ_") and v]
PMIC_KEYS = DEVICE.get("PMIC_KEYS", "")
DARK_TYPES = {"network", "telephony", "timer", "biometric"}

PROCESSES = ["org_kde_powerde", "plasmashell", "kwin_wayland", "lulld", "lull-system", "sigmo", "ModemManager",
             "NetworkManager", "iio-sensor-prox", "vigild", "feedbackd", "pipewire", "wireplumber", "rtkit-daemon",
             "upowerd", "bluetoothd", "systemd-logind"] + DEVICE.get("PROCESSES", "").split()

# kernel faults; a WARNING is a bug report, not a crash. "corruption" only as a word of its own: the dm-verity options
# restart_on_corruption and ignore_corruption on the command line are none.
KERNEL_FAULT = re.compile(r"Internal error:|Unable to handle kernel|Kernel panic|kernel BUG at|^BUG: |soft lockup|"
                          r"hard LOCKUP|rcu: INFO: rcu_\w+ (self-)?detected stall|blocked for more than \d+ seconds|"
                          r"Out of memory: Killed process|(?<![\w])corruption|^UBSAN:|^KASAN:|Synchronous External Abort|"
                          r"SError")
KERNEL_WARN = re.compile(r"^WARNING: CPU: \d+ PID: \d+ at (\S+)")
# a program the kernel killed with a fault signal (arm64: "comm[pid]: unhandled ...")
USER_FAULT = re.compile(r"^(\S+)\[(\d+)\]: (unhandled|segfault)")
CRASH_SIGNALS = ("SEGV", "ABRT", "BUS", "ILL", "FPE", "TRAP", "SYS")
# a restart of these processes is reported (pid changed between two checks)
WATCH_PIDS = ["plasmashell", "kwin_wayland", "org_kde_powerde", "lulld", "sigmo", "ModemManager", "NetworkManager",
              "feedbackd", "pipewire", "wireplumber", "upowerd", "systemd-logind", "iio-sensor-prox", "vigild"]

KEY_POWER = 116
EV_KEY = 1
BTN_TOUCH = 0x14a
EVIOCSCLOCKID = 0x400445a0
INPUT_EVENT = struct.Struct("llHHi")
EV_SYN, EV_ABS = 0, 3
ABS_MT_SLOT, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_TRACKING_ID = 0x2f, 0x35, 0x36, 0x39
EVIOCGABS = 0x80184540      # + axis, struct input_absinfo

# The edge of the panel at the top of the picture, by the rotation KScreen names. Upside down is left out: the
# gestures of the navigation come from that edge otherwise, and each would ask the shell.
TOP_EDGE = {1: "top", 2: "left", 8: "right"}


def now_wall():
    return time.time()


def mono():
    return time.monotonic()


def read(path, default=None):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return default


def run(cmd, timeout=10):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout).stdout
    except (OSError, subprocess.SubprocessError):
        return ""


def wall_str(t):
    return time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(t)) + ".%02d" % int((t % 1) * 100)


def template(msg):
    return re.sub(r"0x[0-9a-fA-F]+|\d+", "N", msg)[:160]


def user_run(cmd, timeout=10):
    """A command on the session bus of the user, "" on an error."""
    try:
        pw = pwd.getpwnam(USER)
        env = {"PATH": "/usr/bin:/bin", "HOME": pw.pw_dir,
               "LANG": "C.UTF-8", "XDG_RUNTIME_DIR": "/run/user/%d" % pw.pw_uid,
               "DBUS_SESSION_BUS_ADDRESS": "unix:path=/run/user/%d/bus" % pw.pw_uid,
               "WAYLAND_DISPLAY": "wayland-0", "QT_QPA_PLATFORM": "wayland"}
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=env, cwd="/",
                              user=pw.pw_uid, group=pw.pw_gid, extra_groups=[]).stdout.strip()
    except (KeyError, OSError, subprocess.SubprocessError):
        return ""


class Swipe:
    """Follows a single finger on a touchscreen; feed() returns the edge a finished swipe came from."""
    EDGE = 0.025        # the swipe starts this close to the edge (share of the side): the height of the status bar
    LENGTH = 0.15       # and goes this far into the screen

    def __init__(self, fd):
        self.size = []
        for axis in (ABS_MT_POSITION_X, ABS_MT_POSITION_Y):
            info = fcntl.ioctl(fd, EVIOCGABS + axis, bytes(24))
            self.size.append(struct.unpack("6i", info)[2] or 1)
        self.pos = [0, 0]
        self.slot = 0
        self.start = None       # position at the press, None without a finger
        self.pressed = False    # press in the current frame
        self.single = True

    def feed(self, typ, code, val):
        if typ == EV_SYN:
            if self.pressed:
                self.start, self.pressed = list(self.pos), False
        elif typ != EV_ABS:
            return None
        elif code == ABS_MT_SLOT:
            self.slot = val
        elif self.slot:
            self.single = False
        elif code == ABS_MT_POSITION_X:
            self.pos[0] = val
        elif code == ABS_MT_POSITION_Y:
            self.pos[1] = val
        elif code == ABS_MT_TRACKING_ID:
            if val >= 0:
                self.pressed = self.single = True
            else:
                start, self.start = self.start, None
                if start and self.single:
                    return self.edge(start)
        return None

    def edge(self, start):
        x, y = (a / b for a, b in zip(start, self.size))
        dx, dy = ((b - a) / c for a, b, c in zip(start, self.pos, self.size))
        if abs(dy) * self.size[1] > abs(dx) * self.size[0]:
            if abs(dy) >= self.LENGTH:
                return "top" if y <= self.EDGE and dy > 0 else "bottom" if y >= 1 - self.EDGE and dy < 0 else None
        elif abs(dx) >= self.LENGTH:
            return "left" if x <= self.EDGE and dx > 0 else "right" if x >= 1 - self.EDGE and dx < 0 else None
        return None


class Output:
    def __init__(self):
        os.makedirs(DATA, exist_ok=True)
        self.files = {}

    def _file(self, name):
        path = os.path.join(DATA, name)
        f = self.files.get(name)
        if f and f.tell() > ROTATE:
            f.close()
            os.replace(path, path + ".1")
            f = None
        if not f:
            f = open(path, "a")
            self.files[name] = f
        return f

    def write(self, name, line, sync=False):
        f = self._file(name)
        f.write(line + "\n")
        f.flush()
        if sync:
            os.fsync(f.fileno())

    def json(self, name, obj, sync=False):
        self.write(name, json.dumps(obj, ensure_ascii=False, separators=(",", ":")), sync)


class Watcher:
    def __init__(self):
        self.out = Output()
        self.q = queue.Queue()
        self.swipes = queue.Queue()     # (mono, edge) of the swipes from an edge of the panel
        self.boot = read("/proc/sys/kernel/random/boot_id", "")
        self.state = self.load_state()
        self.counts = {}
        self.irq_names = {}
        self.refresh_irq_names()
        self.inputs = []            # (mono, device, kind)
        self.cycle = None           # kernel view of the current sleep cycle
        self.pending = None         # finished kernel cycle waiting for PowerDevil's decision
        self.last_exit = None       # mono of the last resume
        self.pd_state = None
        self.pd_reason = ""
        self.pd_since = mono()
        self.pd_last_dark = ""
        self.display = None
        self.display_since = mono()
        self.dark_since = None      # mono since the system runs with the display off
        self.dark_kind = None       # "wake" or "idle"
        self.dark_episode = None
        self.last_input = 0.0
        self.display_episode = None
        self.started = mono()
        self.live = False           # journal reached the present
        self.last_check = 0.0
        self.check_cycle = None
        self.health_base = None
        self.health_fail = {}
        self.health_open = {}
        self.batt_last = None
        self.batt_time = 0.0
        self.upower_path = None
        self.ac = False
        self.suspend_fail = self.read_stat("fail")
        self.last_abort = -1e9
        self.ws_resume = None
        self.calls = []             # mono of call or alarm hints
        self.notify_wakes = self.wake_screen_on_notification()
        self.agg = None
        self.agg_hour = None
        self.pids = {}              # process name -> pid, for restarts
        self.capture = None         # journal lines after a crash: {"f": file, "bis": mono, "n": lines}
        self.recent_crashes = []    # (mono, text) of the last crashes

    # ---------- state ----------
    def load_state(self):
        try:
            with open(os.path.join(DATA, "zustand.json")) as f:
                return json.load(f)
        except (OSError, ValueError):
            return {}

    def save_state(self):
        path = os.path.join(DATA, "zustand.json")
        with open(path + ".neu", "w") as f:
            json.dump(self.state, f)
        os.replace(path + ".neu", path)

    def event(self, cls, severity, text, key=None, **data):
        key = key or text
        n = self.counts.get((cls, key), 0) + 1
        self.counts[(cls, key)] = n
        self.aggregate()["befunde"][cls + "|" + severity + "|" + key] = n
        if severity != "fehler" and n > 5 and n % 50:
            return
        rec = {"t": round(now_wall(), 2), "zeit": wall_str(now_wall()), "klasse": cls, "schwere": severity,
               "text": text, "n": n, "boot": self.boot[:8]}
        if data:
            rec["daten"] = data
        self.out.json("events.jsonl", rec, sync=cls == "reset")

    def read_stat(self, name):
        v = read("/sys/power/suspend_stats/" + name)
        return int(v) if v and v.isdigit() else 0

    def refresh_irq_names(self):
        try:
            with open("/proc/interrupts") as f:
                for line in f:
                    m = re.match(r"\s*(\d+):", line)
                    if m:
                        self.irq_names[int(m.group(1))] = line.split()[-1]
        except OSError:
            pass

    def wake_screen_on_notification(self):
        home = os.path.expanduser("~" + USER)
        v = None
        for line in (read(home + "/.config/plasmamobilerc", "") or "").splitlines():
            if line.startswith("wakeScreenOnNotification="):
                v = line.split("=", 1)[1].strip()
        return v == "true"

    def aggregate(self):
        hour = time.strftime("%Y-%m-%d %H", time.localtime())
        if self.agg is not None and hour != self.agg_hour:
            self.flush_aggregate()
        if self.agg is None:
            self.agg_hour = hour
            self.agg = {"stunde": hour, "boot": self.boot[:8], "zyklen": 0, "schlaf_ms": 0, "wach_s": 0.0,
                        "uAh_schlaf": 0, "ktyp": {}, "pd": {}, "abbrueche": 0, "quellen": {}, "aktiv_vorher": {},
                        "kabel_s": 0.0, "anzeige_an_s": 0.0, "befunde": {}}
        return self.agg

    def out_current(self):
        path = os.path.join(DATA, "stunde-aktuell.json")
        with open(path + ".neu", "w") as f:
            json.dump(self.agg, f)
        os.replace(path + ".neu", path)

    def flush_aggregate(self):
        if self.agg:
            self.out.json("stunden.jsonl", self.agg)
        self.agg = None

    def add_cycle(self, c, pd):
        a = self.aggregate()
        a["zyklen"] += 1
        a["schlaf_ms"] += c.get("schlaf_ms") or 0
        a["uAh_schlaf"] += c.get("uAh") or 0
        if pd.get("wach_vorher_s"):
            a["wach_s"] += pd["wach_vorher_s"]
        a["ktyp"][c["ktyp"]] = a["ktyp"].get(c["ktyp"], 0) + 1
        d = "%s/%s" % (pd.get("pd"), pd.get("pd_grund"))
        a["pd"][d] = a["pd"].get(d, 0) + 1
        if c["abbruch"]:
            a["abbrueche"] += 1
        for k, v in (c.get("quellen") or {}).items():
            q = a["quellen"].setdefault(k, [0, 0, 0, 0])
            for i in range(4):
                q[i] += v[i]
        for k in pd.get("aktiv_vorher") or {}:
            a["aktiv_vorher"][k] = a["aktiv_vorher"].get(k, 0) + 1

    # ---------- start ----------
    def stand(self):
        extra = DEVICE.get("PACKAGES", "").replace("{release}", os.uname().release).split()
        pkgs = run(["dpkg-query", "-W", "-f", "${Package} ${Version}\n", "powerdevil", "libpowerdevilcore2", "lull",
                    "sigmo", "plasma-mobile", "feedbackd", "modemmanager", "network-manager", "kwin-wayland"] + extra +
                   ["vigil", "plasma-dialer", "kscreenlocker"])
        cmdline = read("/proc/cmdline", "")
        keep = [w for w in cmdline.split() if w.split("=")[0] in ("mem_sleep_default", "loglevel", "console",
                                                                    "printk.console_suspend", "androidboot.bootreason",
                                                                    "androidboot.slot_suffix",
                                                                    "androidboot.startupmode")]
        self.event("info", "info", "start", kernel=os.uname().release, build=os.uname().version,
                   pakete=pkgs.split("\n")[:-1], cmdline=keep, wakeScreenOnNotification=self.notify_wakes)

    def check_previous_boot(self):
        if self.state.get("boot") == self.boot:
            return
        prev = self.state.get("boot")
        self.state = {"boot": self.boot}
        self.save_state()
        boots = run(["journalctl", "--list-boots", "--no-pager", "-q"]).strip().splitlines()
        if len(boots) < 2:
            return
        prev_id = boots[-2].split()[1]
        tail = run(["journalctl", "-b", prev_id, "-n", "400", "--no-pager", "-o", "short-monotonic"], timeout=30)
        console = read("/sys/fs/pstore/console-ramoops-0", "") or ""
        clean_console = re.search(r"reboot: (Restarting system|Power down|System halted)", console[-4000:])
        clean_journal = "Journal stopped" in tail[-3000:] or "systemd-shutdown" in tail[-6000:]
        mbm = self.mbm_status()
        bootreason = re.search(r"androidboot.bootreason=(\S+)", read("/proc/cmdline", "") or "")
        # Qualcomm boot loaders: power-on reason as the boot loader saw it
        startupmode = re.search(r"androidboot.startupmode=(\S+)", read("/proc/cmdline", "") or "")
        last_lines = [l for l in tail.splitlines() if l.strip()][-3:]
        info = {"vorher": prev_id[:8], "bootreason": bootreason.group(1) if bootreason else "",
                "mbm": mbm, "journal_ende": last_lines,
                "pstore_ende": [l for l in console.splitlines() if l.strip()][-6:]}
        if startupmode:
            info["startupmode"] = startupmode.group(1)
        wdt = self.mbm_abnormal(mbm)
        bootstatus = read("/sys/class/watchdog/watchdog0/bootstatus")
        if bootstatus is not None:
            info["watchdog_bootstatus"] = bootstatus
            # WDIOF_CARDRESET: the watchdog reset the system; decides only without a boot loader log
            if not mbm and bootstatus.isdigit() and int(bootstatus) & 0x20:
                wdt = "bootstatus " + bootstatus
        info["wdt_status"] = wdt
        if clean_console or (clean_journal and not wdt):
            self.event("info", "info", "restart after a clean shutdown", **info)
            return
        where = "unknown"
        lines = console.splitlines()
        pm = [l for l in lines if re.search(r"PM: suspend (entry|exit)|spm sleep \d+: (enter|woke)", l)]
        if pm and ("enter" in pm[-1] or "entry" in pm[-1]):
            where = "asleep (last SPM phase without woke)" if "spm sleep" in pm[-1] else "in the sleep transition"
        elif pm:
            where = "awake (after the last sleep)"
        elif lines:
            where = "awake (no sleep since the start)"
        if "failed to come online" in console:
            where = "in resume (the CPU did not come up)"
        fault = [l for l in lines if KERNEL_FAULT.search(l.split("] ", 1)[-1])]
        if fault:
            where += "; Kernel: " + fault[0].split("] ", 1)[-1][:120]
            info["kernel_fehler"] = [l[:200] for l in fault[:6]]
        d = os.path.join(DATA, "resets", time.strftime("%Y%m%d-%H%M%S") + "-" + prev_id[:8])
        os.makedirs(d, exist_ok=True)
        for name in os.listdir("/sys/fs/pstore"):
            data = read("/sys/fs/pstore/" + name, "")
            with open(os.path.join(d, name + ".txt"), "w") as f:
                f.write(data or "")
        with open(os.path.join(d, "journal-ende.txt"), "w") as f:
            f.write(tail)
        with open(os.path.join(d, "mbm.txt"), "w") as f:
            f.write("\n".join(mbm) + "\n")
        self.event("reset", "fehler", "reset without a shutdown, " + where, ort=where, ablage=d, **info)

    @staticmethod
    def mbm_abnormal(mbm):
        # the preloader of the boot after a watchdog reset reports it; the boot loader may restart once more
        # (full_reset), then the running boot has a new sequence with POFFSTS 0x20
        if not mbm:
            return None
        m = re.search(r"wdt_status=(0x\w+)", mbm[-1])
        if m:
            return m.group(1)
        if len(mbm) > 1 and "POFFSTS=0x20" in mbm[-1]:
            m = re.search(r"wdt_status=(0x\w+)", mbm[-2])
            if m:
                return m.group(1)
        return None

    def mbm_status(self):
        # Motorola boot loader log (reserved memory, MOTO_BOOTLOG): watchdog status per boot sequence; only the summary
        try:
            addr, size = (int(x, 0) for x in DEVICE.get("MOTO_BOOTLOG", "").split())
        except ValueError:
            return []
        try:
            fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
            import mmap
            buf = bytes(mmap.mmap(fd, size, mmap.MAP_SHARED, mmap.PROT_READ, offset=addr)[:])
            os.close(fd)
        except (OSError, ValueError):
            return []
        segs = {}
        ms = list(re.finditer(rb"MOTO LOG Sequence: (\d+)", buf))
        for i, m in enumerate(ms):
            end = ms[i + 1].start() if i + 1 < len(ms) and ms[i + 1].start() > m.start() else len(buf)
            n = int(m.group(1))
            segs[n] = segs.get(n, b"") + buf[m.end():end]
        res = []
        for n in sorted(segs)[-3:]:
            s = segs[n]
            w = re.findall(rb"wdt_status:(0x[0-9a-f]+)", s)
            p = re.findall(rb"POFFSTS\[0xe\]=(0x[0-9a-f]+)", s)
            res.append("%d wdt_status=%s%s POFFSTS=%s" % (n, w[-1].decode() if w else "-",
                                                         " full_reset" if b"full_reset" in s else "",
                                                         p[-1].decode() if p else "-"))
        return res

    # ---------- readers ----------
    def journal_reader(self):
        fields = "MESSAGE,PRIORITY,SYSLOG_IDENTIFIER,_COMM,_TRANSPORT,_SOURCE_MONOTONIC_TIMESTAMP,UNIT,USER_UNIT,_PID"
        while True:
            cmd = ["journalctl", "-f", "-o", "json", "--output-fields=" + fields, "--no-tail"]
            cur = self.state.get("cursor")
            if cur:
                cmd.append("--after-cursor=" + cur)
            else:
                cmd += ["-b"]
            p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, bufsize=1 << 16)
            for line in p.stdout:
                try:
                    e = json.loads(line)
                except ValueError:
                    continue
                self.q.put(("j", e))
            p.wait()
            time.sleep(5)

    def input_reader(self):
        fds = {}
        swipes = {}
        while True:
            for dev in glob.glob("/dev/input/event*"):
                if dev in fds.values():
                    continue
                name = read("/sys/class/input/%s/device/name" % os.path.basename(dev), "")
                if name in ("regulator-haptic", "Speakup") or "Jack" in name:
                    continue
                try:
                    fd = os.open(dev, os.O_RDONLY | os.O_NONBLOCK)
                    fcntl.ioctl(fd, EVIOCSCLOCKID, struct.pack("i", time.CLOCK_MONOTONIC))
                except OSError:
                    continue
                fds[fd] = dev
                try:
                    swipes[fd] = Swipe(fd)
                except OSError:
                    swipes.pop(fd, None)    # no touchscreen
                self.q.put(("idev", dev, name))
            try:
                ready, _, _ = select.select(list(fds), [], [], 60)
            except OSError:
                ready = []
            for fd in ready:
                try:
                    data = os.read(fd, INPUT_EVENT.size * 64)
                except OSError:
                    os.close(fd)
                    fds.pop(fd, None)
                    continue
                name = read("/sys/class/input/%s/device/name" % os.path.basename(fds[fd]), "?")
                for off in range(0, len(data) - INPUT_EVENT.size + 1, INPUT_EVENT.size):
                    sec, usec, typ, code, val = INPUT_EVENT.unpack_from(data, off)
                    if typ == EV_KEY and val == 1:
                        self.q.put(("in", sec + usec / 1e6, name, "touch" if code == BTN_TOUCH else code))
                    if fd in swipes:
                        edge = swipes[fd].feed(typ, code, val)
                        if edge in TOP_EDGE.values():
                            self.swipes.put((sec + usec / 1e6, edge))

    # ---------- action drawer ----------
    @staticmethod
    def top_edge():
        """The edge of the panel at the top of the picture, by the rotation of the built-in display."""
        try:
            for out in json.loads(user_run(["kscreen-doctor", "-j"]))["outputs"]:
                if out["name"].startswith("DSI"):
                    return TOP_EDGE.get(out["rotation"])
        except (ValueError, KeyError, TypeError):
            pass
        return None

    @staticmethod
    def drawer_open():
        out = user_run(["busctl", "--user", "--timeout=8", "call", "org.kde.plasmashell", "/Mobile",
                        "org.kde.plasmashell", "isActionDrawerOpen"])
        return {"b true": True, "b false": False}.get(out)

    @staticmethod
    def active_window():
        """Class of the active window, with "(fullscreen)"; KWin tells it only to a script, through the journal."""
        name = "tuxling-alltag-%d" % time.monotonic_ns()
        kwin = ["busctl", "--user", "call", "org.kde.KWin"]
        since = "@%.3f" % (now_wall() - 0.5)
        num = user_run(kwin + ["/Scripting", "org.kde.kwin.Scripting", "loadScript", "ss", WINDOW_SCRIPT, name])
        if not num.startswith("i ") or num == "i -1":
            return "?"
        user_run(kwin + ["/Scripting/Script" + num[2:], "org.kde.kwin.Script", "run"])
        time.sleep(0.3)
        user_run(kwin + ["/Scripting", "org.kde.kwin.Scripting", "unloadScript", "s", name])
        out = re.findall(r"tuxling-alltag window: (.*)", run(["journalctl", "-o", "cat", "--since", since,
                                                               "--grep", "tuxling-alltag window: "]))
        return out[-1].strip() if out else "?"

    def swipe_check(self):
        """Own thread: did a swipe from the top edge open the action drawer? Asks only after such a swipe."""
        while True:
            t, edge = self.swipes.get()
            is_open, answer = False, 0.0
            for after in DRAWER_AFTER:      # again later: a busy shell opens it late
                time.sleep(max(0.0, t + after - mono()))
                asked = mono()
                is_open = self.drawer_open()
                answer = max(answer, mono() - asked)
                if is_open:
                    break
            if is_open or not self.swipes.empty():
                continue    # all is well, or the next swipe came right away
            if user_run(["busctl", "--user", "call", "org.freedesktop.ScreenSaver", "/ScreenSaver",
                         "org.freedesktop.ScreenSaver", "GetActive"]) != "b false":
                continue    # the lock screen has a drawer of its own
            if edge != self.top_edge():
                continue
            data = {"kante": edge, "fenster": self.active_window(), "antwort_s": round(answer, 2),
                    "last": (read("/proc/loadavg", "") or "").split(" ")[0]}
            data["spaeter_offen"] = self.drawer_open()
            self.q.put(("swipe", t, data))

    def on_swipe(self, t, data):
        if self.last_exit is not None and t > self.last_exit:
            data["s_nach_resume"] = round(t - self.last_exit, 1)
        severity, text = "hinweis", "swipe from the top did not open the action drawer"
        if self.test_holder(self.holders_now()):
            severity = "info"
        elif data["spaeter_offen"]:
            text = "swipe from the top opened the action drawer late"
        elif data["fenster"].endswith("(fullscreen)"):
            severity = "info"   # the application may take the first swipe
        self.event("eingabe", severity, text, key="schublade-" + text, **data)

    # ---------- journal ----------
    def on_journal(self, e):
        msg = e.get("MESSAGE")
        if isinstance(msg, list):
            msg = bytes(msg).decode("utf-8", "replace")
        if not isinstance(msg, str):
            return
        self.state["cursor"] = e.get("__CURSOR")
        kernel = e.get("_TRANSPORT") == "kernel"
        src = e.get("_SOURCE_MONOTONIC_TIMESTAMP") if kernel else None
        t = int(src or e.get("__MONOTONIC_TIMESTAMP", 0)) / 1e6
        wall = int(e.get("__REALTIME_TIMESTAMP", 0)) / 1e6
        if not self.live and wall > now_wall() - 3:
            self.live = True
        prio = int(e.get("PRIORITY", 6))
        ident = e.get("SYSLOG_IDENTIFIER") or e.get("_COMM") or "?"
        cap = self.capture
        if cap:
            if t > cap["bis"] or cap["n"] > 300:
                self.capture = None
            else:
                cap["n"] += 1
                with open(cap["f"], "a") as f:
                    f.write("%s [%10.3f] %s: %s\n" % (wall_str(wall), t, ident, msg))
        relevant = False
        if kernel:
            relevant = self.on_kernel(msg, t, wall, prio)
        elif "wakestate:" in msg:
            relevant = True
            self.on_wakestate(msg, t, wall)
        else:
            relevant = self.on_service(msg, t, wall, prio, ident, e)
        if relevant:
            self.out.write("spur.log", "%s [%10.3f] %s: %s" % (wall_str(wall), t, ident, msg))

    def crash(self, severity, text, key, t, wall, msg, **data):
        """A crash: the finding and, for the next seconds, the journal lines in abstuerze/."""
        d = os.path.join(DATA, "abstuerze")
        os.makedirs(d, exist_ok=True)
        name = os.path.join(d, time.strftime("%Y%m%d-%H%M%S", time.localtime(wall)) + "-" +
                            re.sub(r"[^\w.-]", "_", key)[:40] + ".txt")
        if not self.capture:
            with open(name, "a") as f:
                f.write("%s [%10.3f] %s\n" % (wall_str(wall), t, msg))
            self.capture = {"f": name, "bis": t + 5, "n": 0}
            data["ablage"] = name
        if self.cycle:
            data["wann"] = "in the sleep transition"
        elif self.last_exit is not None and 0 <= t - self.last_exit < 30:
            data["wann"] = "after waking up"
        self.recent_crashes.append((t, text))
        self.event("absturz", severity, text, key=key, meldung=msg[:300], **data)

    def on_kernel(self, msg, t, wall, prio):
        if KERNEL_FAULT.search(msg):
            self.crash("fehler", "Kernel: " + msg[:120], "k:" + template(msg)[:60], t, wall, msg)
            return True
        m = KERNEL_WARN.match(msg)
        if m:
            self.crash("hinweis", "kernel warning " + m.group(1), "kw:" + m.group(1).split("+")[0], t, wall, msg)
            return True
        m = USER_FAULT.match(msg)
        if m:
            self.crash("fehler", "program crashed: " + m.group(1), "p:" + m.group(1), t, wall, msg)
            return True
        m = re.match(r"PM: suspend entry \((\w+)\)", msg)
        if m:
            self.end_awake(t, wall)
            self.cycle = {"entry_t": t, "entry_wall": wall, "art": m.group(1), "phasen": 0, "irq": None,
                          "abbruch": [], "pd_vorher": self.pd_reason}
            if m.group(1) != "deep":
                self.event("abbruch", "fehler", "sleep type " + m.group(1) + " instead of deep")
            return True
        c = self.cycle
        if msg.startswith("PM: suspend exit"):
            if c:
                c["exit_t"] = t
                fail = self.read_stat("fail")
                if fail > self.suspend_fail and not c["abbruch"]:
                    c["abbruch"].append("suspend_stats fail %d -> %d" % (self.suspend_fail, fail))
                self.suspend_fail = fail
                self.finish_kernel_cycle(t, wall)
            self.last_exit = t
            if self.live:
                self.dark_since, self.dark_kind = mono(), "wake"
            return True
        if not c:
            if prio <= 3:
                self.kernel_error(msg, t)
            return prio <= 3 or "spm" in msg
        m = re.search(r"spm sleep (\d+): enter", msg)
        if m:
            c["phasen"] = int(m.group(1))
            return False
        m = re.match(r"PM: Triggering wakeup from IRQ (\d+)", msg)
        if m:
            if c["irq"] is None:
                c["irq"] = int(m.group(1))
            return True
        m = re.search(r"asleep (\d+) ms, (-?\d+) uAh, average (-?\d+) uA", msg)
        if m:
            c["gauge_ms"], c["uAh"], c["mittel_uA"] = int(m.group(1)), int(m.group(2)), int(m.group(3))
            return True
        m = re.search(r"suspend \d+, wake-up events (0x[0-9a-f]+).*asleep (\d+) ms in (\d+) sleeps, 26 MHz off (\d+)%",
                      msg)
        if m:
            c["spm_events"], c["schlaf_ms"], c["phasen"], c["off26"] = (m.group(1), int(m.group(2)),
                                                                        int(m.group(3)), int(m.group(4)))
            return True
        if re.search(r"Abort|abort|failed to suspend|Freezing.*failed|Wakeup pending|wake(up)? event.*detected", msg):
            c["abbruch"].append(msg[:200])
            return True
        if prio <= 3:
            self.kernel_error(msg, t)
            return True
        return False

    def kernel_error(self, msg, t):
        if self.capture:
            return  # the trace of a crash, kept in abstuerze/
        if self.cycle:
            when = "in the sleep transition"
        elif 0 <= t - self.last_abort < 15:
            when = "after an aborted sleep"
        elif self.last_exit is not None and 0 <= t - self.last_exit < 15:
            when = "after waking up"
        else:
            when = "awake"
        self.event("fehler", "hinweis", "Kernel: " + msg[:200], key="k:" + template(msg), wann=when)

    def on_service(self, msg, t, wall, prio, ident, e):
        if ident == "org_kde_powerdevil" or ident == "powerdevil":
            if "unknown type" in msg:
                self.event("weckart", "fehler", "PowerDevil: kind of wake-up unknown", key="pd-unknown", meldung=msg[:300])
                return True
            if "did not suspend" in msg or "not carried out" in msg:
                self.event("abbruch", "hinweis", "PowerDevil: " + msg[:160], key="pd:" + template(msg))
                return True
            return False
        if ident == "lulld" and "resumed:" in msg:
            return True
        if ident == "ModemManager" and re.search(r"call.*(ringing|incoming|state changed)", msg, re.I):
            self.calls.append(t)
            return True
        if ident in ("kclockd", "plasma-dialer", "modem-daemon") and re.search(r"alarm|ring|call", msg, re.I):
            self.calls.append(t)
            return True
        m = re.search(r"Process \d+ \((.+?)\) of user \d+ (dumped core|terminated abnormally)", msg)
        if ident == "systemd-coredump" and m:
            self.crash("fehler", "program crashed: " + m.group(1), "p:" + m.group(1), t, wall, msg[:3000])
            return True
        m = re.search(r"KCrash: Application '(.+?)' crashing", msg)
        if m:
            self.crash("fehler", "program crashed: " + m.group(1), "p:" + m.group(1), t, wall, msg)
            return True
        if ident == "systemd-oomd" and "Killed" in msg:
            self.crash("fehler", "systemd-oomd: " + msg[:120], "oomd", t, wall, msg)
            return True
        unit = e.get("UNIT") or e.get("USER_UNIT") or ""
        m = re.search(r"Main process exited, code=(dumped|killed), status=\d+/(\w+)", msg)
        if ident == "systemd" and m and m.group(2) in CRASH_SIGNALS + ("KILL",):
            sev = "hinweis" if m.group(2) == "KILL" else "fehler"
            self.crash(sev, "service crashed: %s (SIG%s)" % (unit, m.group(2)), "u:" + unit, t, wall, msg)
            return True
        m = re.search(r"Failed with result '(core-dump|signal|oom-kill|watchdog)'", msg)
        if ident == "systemd" and m:
            if m.group(1) in ("oom-kill", "watchdog"):
                self.crash("fehler", "service %s: %s" % (m.group(1), unit), "u:" + unit + m.group(1), t, wall, msg)
            return True
        if unit == "systemd-suspend.service" or ident == "systemd-sleep" and "Failed to put system to sleep" in msg:
            # an aborted suspend, recorded with its sleep cycle
            if self.cycle is not None and "Failed to put" in msg:
                self.cycle["abbruch"].append(msg[:200])
            return True
        if ident in ("systemd", "systemd-coredump") and (
                "Failed with result" in msg or re.search(r"code=(killed|dumped)", msg) or "dumped core" in msg):
            self.event("ausfall", "fehler", "service: " + (unit or "") + " " + msg[:200], key="d:" + unit + template(msg),
                       nach_aufwachen=self.last_exit is not None and 0 <= mono() - self.last_exit < 30)
            return True
        if ident == "rtkit-daemon" and re.search(r"canary|starv|watchdog", msg, re.I):
            self.event("ausfall", "hinweis", "rtkit: " + msg[:200], key="rtkit:" + template(msg))
            return True
        if prio <= 2:
            self.event("fehler", "hinweis", ident + ": " + msg[:200], key="s:" + ident + template(msg))
            return True
        return False

    # ---------- sleep cycles ----------
    def kernel_type(self, c):
        irq = c.get("irq")
        if irq is None:
            return "keine", ""
        if irq not in self.irq_names:
            self.refresh_irq_names()
        name = self.irq_names.get(irq, "?")
        for rx, typ in IRQ_TYPES:
            if rx.search(name):
                if typ == "pmic":
                    keys = self.inputs_between(c["exit_t"] - 2, c["exit_t"] + 3, PMIC_KEYS)
                    return ("input" if keys else "timer"), name
                return typ, name
        return "unbekannt", name

    def inputs_between(self, a, b, device=None):
        return [i for i in self.inputs if a <= i[0] <= b and (device is None or i[1] == device)]

    def finish_kernel_cycle(self, t, wall):
        c = self.cycle
        self.cycle = None
        c["ktyp"], c["irq_name"] = self.kernel_type(c)
        c["exit_wall"] = wall
        if c.get("schlaf_ms") is None and not c["abbruch"]:
            c["abbruch"].append("no sleep")
        c["quellen"] = self.wakeup_delta() if self.live else {}
        self.pending = c
        self.pending_since = mono()

    def finish_cycle(self, pd):
        c = self.pending
        self.pending = None
        if not c:
            return
        c.update(pd)
        c["entry"] = wall_str(c["entry_wall"])
        k = c["ktyp"]
        pd_state = pd.get("pd")
        cons = pd.get("pd_verbraucher", [])
        ptypes = set()
        for x in cons:
            n = x.split()[0]
            n = "timer" if n.startswith("timer") else n
            if n in DARK_TYPES:
                ptypes.add(n)
        problem = None
        if c["abbruch"]:
            # the kernel resumed the devices it had suspended already, the rest stayed awake
            self.last_abort = c["exit_t"]
            self.event("abbruch", "hinweis", "sleep aborted", key="abbruch",
                       gruende=c["abbruch"][:3], pd=pd_state, pd_grund=pd.get("pd_grund"), irq=c.get("irq_name"))
        elif k in DARK_TYPES:
            if pd_state == "Awake":
                problem = "kernel %s (IRQ %s), PowerDevil Awake/%s" % (k, c.get("irq_name"), pd.get("pd_grund"))
            elif ptypes and k not in ptypes:
                problem = "Kernel %s (IRQ %s), PowerDevil %s" % (k, c.get("irq_name"), ",".join(sorted(ptypes)))
        elif k in ("input", "powermanagement"):
            if pd_state == "Dark":
                problem = "kernel %s (IRQ %s), PowerDevil stayed dark" % (k, c.get("irq_name"))
        elif k == "modem-wdt":
            self.event("ausfall", "fehler", "the modem watchdog woke the phone", key="md-wdt")
        elif k in ("unbekannt", "keine") and pd_state == "Awake":
            problem = "Weckquelle %s (IRQ %s), PowerDevil Awake" % (k, c.get("irq_name"))
        if problem:
            self.event("weckart", "fehler", "wrong kind of wake-up: " + problem, key="w:" + problem.split(",")[0],
                       zyklus=c["entry"], verbraucher=cons)
        if pd_state == "Awake" and not c["abbruch"]:
            self.display_on_reason(pd.get("pd_grund"), c["exit_t"], k, problem)
        out = {x: c.get(x) for x in ("entry", "art", "schlaf_ms", "phasen", "off26", "spm_events", "irq", "irq_name",
                                     "ktyp", "uAh", "mittel_uA", "abbruch", "pd", "pd_grund", "pd_verbraucher",
                                     "pd_halter", "pd_vorher", "quellen", "aktiv_vorher", "wach_vorher_s")}
        out["exit"] = wall_str(c["exit_wall"])
        out["kabel"] = self.ac
        self.out.json("zyklen.jsonl", out)
        self.add_cycle(c, pd)

    def end_awake(self, t, wall):
        # the system enters suspend: close the awake period
        if self.pending:
            self.finish_cycle({"pd": "?", "pd_grund": "no decision"})
        self.close_dark_episode(t, "sleep")
        self.dark_since = None
        self.awake_before = (t - self.last_exit) if self.last_exit is not None else None

    # ---------- wakeup sources ----------
    def wakeup_sources(self):
        res = {}
        for d in glob.glob("/sys/class/wakeup/wakeup*"):
            try:
                name = read(d + "/name")
                ev = int(read(d + "/event_count", "0"))
                tot = int(read(d + "/total_time_ms", "0"))
                act = int(read(d + "/active_time_ms", "0"))
            except ValueError:
                continue
            key = "%s(%s)" % (name, os.path.basename(d)[6:])
            res[key] = (ev, tot, act)
        return res

    def wakeup_snapshot_before(self):
        # the system is about to suspend: sources active right now would abort a suspend under the wakeup_count
        # protocol; their totals since the resume show how long drivers keep them active
        now = self.wakeup_sources()
        active = {k: v[2] for k, v in now.items() if v[2] > 0}
        self.ws_before = now
        self.active_before = active

    def wakeup_delta(self):
        now = self.wakeup_sources()
        prev = self.ws_resume or {}
        before = getattr(self, "ws_before", None) or prev
        delta = {}
        for k, (ev, tot, act) in now.items():
            p = prev.get(k, (ev, tot, act))
            b = before.get(k, p)
            de, dt = ev - p[0], tot - p[1]
            if de or dt:
                # events and active ms since the previous resume, of them during the suspend transition
                delta[k] = [de, dt, ev - b[0], tot - b[1]]
        self.ws_resume = now
        self.ws_before = None
        return delta

    # ---------- PowerDevil wake state ----------
    def on_wakestate(self, msg, t, wall):
        m = re.search(r"wakestate: (\w+) -> (\w+) reason=(\S+) consumers=\[(.*?)\] holders=\[(.*?)\]", msg)
        if m:
            old, new, reason, cons, holders = m.groups()
            cons = [x.strip() for x in cons.split(",") if x.strip()]
            holders = [x.strip() for x in holders.split(",") if x.strip()]
            self.pd_state, self.pd_reason, self.pd_since = new, reason, t
            if new == "Suspending":
                if self.live:
                    self.wakeup_snapshot_before()
                return
            if old == "Suspending":
                pd = {"pd": new, "pd_grund": reason, "pd_verbraucher": cons, "pd_halter": holders,
                      "aktiv_vorher": getattr(self, "active_before", {}),
                      "wach_vorher_s": round(self.awake_before, 2) if getattr(self, "awake_before", None) else None}
                self.active_before = {}
                if self.pending:
                    self.finish_cycle(pd)
                if new == "Dark":
                    self.dark_since, self.dark_kind = t, "wake"
                else:
                    self.close_dark_episode(t, "Awake/" + reason)
                    self.dark_since = None
                return
            if new == "Awake":
                self.close_dark_episode(t, "Awake/" + reason)
                self.dark_since = None
                self.display_on_reason(reason, t, None, None)
            elif new == "Dark":
                self.dark_since = t
                self.dark_kind = "idle" if reason in ("display-idle", "display-off", "request-expired") else "wake"
            return
        m = re.search(r"wakestate: dark for (\d+) s, consumers=\[(.*?)\] holders=\[(.*?)\]", msg)
        if m:
            self.pd_last_dark = msg
            self.pd_last_dark_t = mono()
            return
        if "dark without consumer" in msg:
            self.event("wach", "fehler", "PowerDevil: dark without consumers and holders", key="pd-dark-none",
                       meldung=msg[:300])
        elif "did not suspend" in msg:
            self.event("abbruch", "hinweis", "PowerDevil: sleep not carried out, new attempt", key="pd-retry",
                       meldung=msg[:300])
        elif "is not the owner" in msg:
            self.event("fehler", "hinweis", "PowerDevil: " + msg[:200], key="pd-owner")

    def display_on_reason(self, reason, t, ktyp, problem):
        # the display is on: input, call, alarm, fingerprint, cable explain it; a test that reserved the phone
        # turns it on itself
        if reason not in ("fingerprint",) and self.live and self.test_holder(self.holders_now()):
            self.event("anzeige", "info", "display on in test operation (claim), reason %s" % reason,
                       key="a-test-" + str(reason))
            return
        if reason in ("user",):
            ins = self.inputs_between(t - INPUT_BEFORE, t + 1)
            if not ins:
                self.event("anzeige", "fehler", "display on without input (reason user)", key="a-user")
            return
        if reason == "resume":
            if ktyp in ("input", "powermanagement"):
                return
            if problem:
                return  # recorded as a wrong wakeup type already
            if ktyp is None:
                return
            self.event("anzeige", "fehler", "display on after wake-up %s" % ktyp, key="a-resume-" + str(ktyp))
            return
        if reason == "wakeup":
            # telephony (call) and kclock (alarm) request it; with nobody calling, look for a hint around it
            if not [c for c in self.calls if abs(c - t) < 30]:
                self.event("anzeige", "fehler", "display on through wakeup() without a call or an alarm", key="a-wakeup")
            return
        if reason == "notification":
            if not self.notify_wakes:
                self.event("anzeige", "fehler", "display on for a notification although the setting is off",
                           key="a-notification")
            return
        if reason in ("fingerprint",):
            return
        self.event("anzeige", "hinweis", "display on, reason " + str(reason), key="a-" + str(reason))

    # ---------- dark and display episodes ----------
    def holders_now(self):
        out = run(["systemd-inhibit", "--list", "--no-pager", "--no-legend"])
        res = []
        for line in out.splitlines():
            if "sleep" in line and line.rstrip().endswith("block") and "handle-" not in line:
                res.append(" ".join(line.split()[:1] + line.split()[5:-1])[:120])
        return res

    def pd_dark_line(self):
        # PowerDevil names the holders 55 s into a dark period; an older line belongs to another one
        return self.pd_last_dark[-300:] if mono() - getattr(self, "pd_last_dark_t", -1e9) < 30 else ""

    @staticmethod
    def test_holder(holders):
        # the reservation of the phone for a test (telefon-belegung) holds it awake on purpose
        return any("belegung" in h for h in holders)

    def open_dark_episode(self, t):
        ep = {"seit": self.dark_since, "wall": now_wall() - (t - self.dark_since), "art": self.dark_kind,
              "halter": self.holders_now(), "pd": self.pd_dark_line(), "lang": False}
        pd_h = re.search(r"holders=\[(.+?)\]", ep["pd"] or "")
        ep["pd_halter"] = pd_h.group(1) if pd_h else ""
        self.dark_episode = ep
        if self.test_holder(ep["halter"] + [ep["pd_halter"]]):
            sev, text = "info", "awake in test operation (claim)"
        elif ep["halter"] or ep["pd_halter"]:
            sev, text = "hinweis", "awake for long with a holder"
        else:
            sev, text = "fehler", "awake without a named reason"
        self.event("wach", sev, text, key="wach-%s-%s" % (text, ep["art"]), dauer_s=round(t - ep["seit"]),
                   art=ep["art"], halter=ep["halter"], pd_zustand=self.pd_state, pd_grund=self.pd_reason,
                   pd=ep["pd"], seit=wall_str(ep["wall"]))

    def close_dark_episode(self, t, how):
        ep = self.dark_episode
        self.dark_episode = None
        if ep:
            self.event("wach", "info", "end of a long time awake", key="wach-ende", dauer_s=round(t - ep["seit"]),
                       art=ep["art"], ende=how, seit=wall_str(ep["wall"]))

    def tick(self):
        t = mono()
        disp = read(self.drm_path + "/dpms", "?") if self.drm_path else "?"
        on = disp == "On"
        a = self.aggregate()
        dt = t - getattr(self, "last_tick", t)
        self.last_tick = t
        if dt < 5:
            if self.display:
                a["anzeige_an_s"] += dt
            if self.ac:
                a["kabel_s"] += dt
        if self.display is None or on != self.display:
            self.display = on
            self.display_since = t
            if not on and self.dark_since is None:
                self.dark_since, self.dark_kind = t, "idle"
            if on and self.live:
                self.display_check = t + 3
                self.display_episode = None
        if on and self.live and getattr(self, "display_check", None) and t >= self.display_check:
            self.display_check = None
            if self.pd_state != "Awake":
                self.event("anzeige", "fehler", "display on in the state %s" % self.pd_state, key="a-dark",
                           pd_grund=self.pd_reason)
        if on and self.live:
            idle = t - max(self.display_since, self.last_input)
            if idle > DISPLAY_IDLE_LIMIT and not self.display_episode:
                self.display_episode = t
                holders = self.holders_now()
                self.event("wach", "info" if self.test_holder(holders) else "fehler",
                           "display stays on without input", key="disp-idle", dauer_s=round(idle),
                           pd=self.pd_state, pd_grund=self.pd_reason, halter=holders)
        if not on and self.live and self.dark_since is not None and self.cycle is None:
            limit = DARK_WAKE_LIMIT if self.dark_kind == "wake" else DARK_IDLE_LIMIT + (120 if self.ac else 0)
            ep = self.dark_episode
            if t - self.dark_since > limit and not ep:
                self.open_dark_episode(t)
            elif ep and not ep["lang"] and t - ep["seit"] > HOLDER_LIMIT:
                ep["lang"] = True
                holders = self.holders_now()
                if not self.test_holder(holders):
                    self.event("wach", "fehler", "awake for more than %d s with the display off" % HOLDER_LIMIT, key="wach-lang",
                               halter=holders, pd_zustand=self.pd_state, pd=self.pd_dark_line(),
                               seit=wall_str(ep["wall"]))
        if self.live and t - self.last_check > CHECK_EVERY and (self.last_exit is None or t - self.last_exit > 4):
            self.health()
        if self.live and t - self.batt_time > 300:
            self.battery()
        self.aggregate()

    # ---------- health after resume ----------
    def health_probe(self):
        r = {}
        comms = set()
        pids = {}
        for p in glob.glob("/proc/[0-9]*/comm"):
            c = read(p)
            if c:
                comms.add(c)
                if c in WATCH_PIDS:
                    pids.setdefault(c, set()).add(int(p.split("/")[2]))
        self.check_restarts(pids)
        for name in PROCESSES:
            r["process " + name] = name in comms
        for d in glob.glob("/sys/class/remoteproc/remoteproc*"):
            r["remoteproc " + (read(d + "/name", "?") or "?")] = read(d + "/state") in ("running", "attached")
        r["iio sensors"] = len(glob.glob("/sys/bus/iio/devices/iio:device*"))
        r["bluetooth hci0"] = os.path.exists("/sys/class/bluetooth/hci0")
        if DEVICE.get("SOUND_CARD"):
            r["tonkarte"] = DEVICE["SOUND_CARD"] in (read("/proc/asound/cards", "") or "")
        nm = run(["nmcli", "-t", "-f", "TYPE,STATE", "dev"])
        r["wlan connected"] = "wifi:connected" in nm
        r["mobile connected"] = "gsm:connected" in nm
        r["modems"] = len([l for l in run(["mmcli", "-L"]).splitlines() if "/Modem/" in l])
        failed = run(["systemctl", "--failed", "--plain", "--no-legend"]).split("\n")
        failed += run(["systemctl", "--user", "-M", USER + "@", "--failed", "--plain", "--no-legend"]).split("\n")
        r["failed"] = sorted(l.split()[0] for l in failed if l.strip())
        return r

    def check_restarts(self, pids):
        # a watched process that is gone and runs again with a new pid restarted; a crash line names the cause
        t, wall = mono(), now_wall()
        for name, new in pids.items():
            old = self.pids.get(name)
            if old and not (old & new):
                # the session (compositor, shell) restarting is what the user sees as a crash
                sev = "fehler" if name in ("plasmashell", "kwin_wayland") else "hinweis"
                if self.test_holder(self.holders_now()):
                    sev = "info"
                self.event("absturz", sev, "restarted: " + name, key="neu-" + name,
                           alt=sorted(old), neu=sorted(new),
                           absturz=[e for e in self.recent_crashes if e[0] > t - 300 and name[:12] in e[1]])
        for name in WATCH_PIDS:
            if name in pids:
                self.pids[name] = pids[name]
        self.recent_crashes = [e for e in self.recent_crashes if e[0] > t - 300]

    def health(self):
        t = mono()
        self.last_check = t
        since = t - self.last_exit if self.last_exit is not None else 1e9
        r = self.health_probe()
        if self.health_base is None:
            if t - self.started < 60:
                return
            self.health_base = r
            self.event("info", "info", "base state", **{k: v for k, v in r.items()})
            return
        base = self.health_base
        for k, v in r.items():
            if k == "failed":
                bad = [u for u in v if u not in base["failed"]]
                ok = not bad
                detail = bad
            elif isinstance(base.get(k), bool):
                if not base[k]:
                    continue
                ok, detail = bool(v), v
            elif isinstance(base.get(k), int):
                ok, detail = v >= base[k], v
            else:
                continue
            if ok:
                if k in self.health_open:
                    since_fail = self.health_open.pop(k)
                    self.event("ausfall", "hinweis", "back: " + k, key="zurueck-" + k,
                               nach_s=round(t - since_fail))
                self.health_fail.pop(k, None)
                continue
            n = self.health_fail.get(k, 0) + 1
            self.health_fail[k] = n
            if k not in self.health_open and (since > 10 or n >= 3):
                self.health_open[k] = t
                self.event("ausfall", "fehler", "failed: " + k, key="aus-" + k, wert=detail,
                           s_nach_resume=round(since, 1) if since < 1e8 else None,
                           s_nach_abbruch=round(t - self.last_abort) if t - self.last_abort < 3600 else None,
                           pd=self.pd_state)

    # ---------- battery ----------
    def battery(self):
        self.batt_time = mono()
        b = self.battery_path()
        if not b:
            return
        cap = read(b + "capacity")
        if cap is None:
            return
        s = {"t": round(now_wall()), "zeit": wall_str(now_wall()), "cap": int(cap), "status": read(b + "status"),
             "uV": int(read(b + "voltage_now", "0") or 0), "uA": int(read(b + "current_now", "0") or 0),
             "temp": int(read(b + "temp", "0") or 0)}
        online = False
        for p in glob.glob("/sys/class/power_supply/*/online"):
            if read(p) == "1":
                online = True
        s["kabel"] = online
        self.ac = online
        up = self.upower()
        if up is not None:
            s["upower"] = up
        s["anzeige"] = self.display
        s["pd"] = self.pd_state
        self.out.json("proben.jsonl", s)
        last = self.batt_last
        self.batt_last = s
        if up is not None and abs(up - s["cap"]) > 2:
            self.event("akku", "fehler", "the battery gauge differs", key="upower", sysfs=s["cap"], upower=up)
        if online and s["status"] == "Discharging":
            self.event("akku", "fehler", "cable in, battery discharges", key="kabel-entlaedt", cap=s["cap"])
        if not online and s["status"] in ("Charging", "Full"):
            self.event("akku", "fehler", "without a cable status " + s["status"], key="ohne-kabel-" + s["status"],
                       cap=s["cap"])
        if online and s["status"] == "Full" and s["cap"] < 95:
            self.event("akku", "fehler", "Full at %d %%" % s["cap"], key="full-low")
        if last and abs(s["cap"] - last["cap"]) >= 5 and s["t"] - last["t"] < 900:
            self.event("akku", "fehler", "charge level jumps %d -> %d %%" % (last["cap"], s["cap"]), key="sprung",
                       sekunden=s["t"] - last["t"])

    def battery_path(self):
        name = DEVICE.get("BATTERY")
        if name:
            return "/sys/class/power_supply/%s/" % name
        for d in sorted(glob.glob("/sys/class/power_supply/*")):
            if read(d + "/type") == "Battery":
                return d + "/"
        return None

    def upower(self):
        if self.upower_path is None:
            paths = [l.strip() for l in run(["upower", "-e"]).splitlines()]
            self.upower_path = next((p for p in paths if "DisplayDevice" in p), "")
        if not self.upower_path:
            return None
        m = re.search(r"percentage:\s+([\d.,]+)%", run(["upower", "-i", self.upower_path]))
        return round(float(m.group(1).replace(",", "."))) if m else None

    # ---------- main ----------
    def main(self):
        self.drm_path = next(iter(glob.glob("/sys/class/drm/card*-DSI-*")), None)
        self.check_previous_boot()
        self.stand()
        self.ws_resume = self.wakeup_sources()
        threading.Thread(target=self.journal_reader, daemon=True).start()
        threading.Thread(target=self.input_reader, daemon=True).start()
        threading.Thread(target=self.swipe_check, daemon=True).start()
        last_save = mono()
        while True:
            try:
                item = self.q.get(timeout=1.0)
            except queue.Empty:
                item = None
            if item:
                if item[0] == "j":
                    self.on_journal(item[1])
                elif item[0] == "in":
                    self.inputs.append(item[1:])
                    self.last_input = max(self.last_input, item[1])
                    if len(self.inputs) > 400:
                        del self.inputs[:200]
                elif item[0] == "swipe":
                    self.on_swipe(*item[1:])
                elif item[0] == "idev":
                    pass
                if not self.q.empty():
                    continue
            if self.pending and mono() - self.pending_since > 10:
                self.finish_cycle({"pd": "?", "pd_grund": "no decision within 10 s"})
            self.tick()
            if mono() - last_save > 30:
                self.save_state()
                if self.agg:
                    self.out_current()
                last_save = mono()


def stop(*_):
    sys.exit(0)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, stop)
    w = Watcher()
    try:
        w.main()
    finally:
        try:
            w.save_state()
            w.flush_aggregate()
        except Exception:
            pass
