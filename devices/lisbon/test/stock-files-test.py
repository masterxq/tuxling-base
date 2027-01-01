#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""stock-files with the lists of its two units against partitions made here: super with metadata of two slots, boot images, vbmeta. The files are random
bytes under the real names, no file of the manufacturer is needed. No phone, no root; needs e2fsprogs."""
import gzip
import hashlib
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "../files/usr/lib/lisbon/stock-files")
KEYMASTER = os.path.join(HERE, "../fingerabdruck/files/usr/lib/lisbon/keymaster.files")
SPEAKER = os.path.join(HERE, "../files/usr/lib/lisbon/speaker.files")
MIB = 1 << 20
failed = 0


def check(name, good, info=""):
    global failed
    print(f"  {name:<78} {'ok' if good else 'FAILED ' + str(info)}")
    failed += not good


def cpio(files):
    out = b""
    for name, data in [*files.items(), ("TRAILER!!!", b"")]:
        fields = [1, 0o100644, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0]
        out += b"070701" + b"".join(b"%08x" % field for field in fields) + name.encode() + b"\0"
        out += bytes(-len(out) % 4) + data
        out += bytes(-len(out) % 4)
    return out


def metadata(entries):
    """One copy of the LP metadata: name -> (sector, sectors)."""
    parts = b"".join(struct.pack("<36sIIII", name.encode(), 1, i, 1, 0) for i, name in enumerate(entries))
    extents = b"".join(struct.pack("<QIQI", count, 0, sector, 0) for sector, count in entries.values())
    header = struct.pack("<IHHI32sI32s", 0x414C5030, 10, 0, 128, b"", len(parts) + len(extents), b"")
    header += struct.pack("<III", 0, len(entries), 52) + struct.pack("<III", len(parts), len(entries), 24) + bytes(24)
    return (header + parts + extents).ljust(65536, b"\0")


class Phone:
    """Linux on slot b, Android on slot a."""

    def __init__(self, work, files=KEYMASTER):
        self.work = work
        self.partitions, self.stock = f"{work}/partitions", f"{work}/stock"
        self.store, self.link, self.list = f"{work}/lib/files", f"{work}/run/files", f"{work}/list"
        for folder in ("partitions", "lib", "run"):
            os.makedirs(f"{work}/{folder}")
        self.files = {}  # path -> (content, source)
        with open(files, encoding="ascii") as real, open(self.list, "w", encoding="ascii") as out:
            for line in real:
                if line.startswith("#"):
                    continue
                _, size, path, source = line.split()
                data = os.urandom(int(size))
                self.files[path] = (data, source)
                out.write(f"{hashlib.sha256(data).hexdigest()} {size} {path} {source}\n")
        self.vendor()
        self.boot("a", self.of("ramdisk"))
        self.boot("b", {"init": b"linux"})
        for name, data in self.of("image").items():
            self.write(f"{name}_b", data + os.urandom(8192))
            self.write(f"{name}_a", os.urandom(8192))  # another version of Android

    def of(self, kind):
        return {source.split("/", 1)[1]: data for data, source in self.files.values() if source.startswith(kind + "/")}

    def write(self, name, data):
        with open(f"{self.partitions}/{name}", "wb") as out:
            out.write(data)

    def vendor(self, change=None):
        """super: slot a names vendor_a; slot b names an area that is overwritten, and one that is broken."""
        tree, image = f"{self.work}/tree", f"{self.work}/vendor.img"
        shutil.rmtree(tree, ignore_errors=True)
        for name, data in self.of("vendor").items():
            os.makedirs(os.path.dirname(f"{tree}/{name}"), exist_ok=True)
            with open(f"{tree}/{name}", "wb") as out:
                out.write(change.get(name, data) if change else data)
        if os.path.exists(image):
            os.unlink(image)
        subprocess.run(["/usr/sbin/mke2fs", "-q", "-t", "ext4", "-d", tree, image, "16M"], check=True)
        with open(image, "rb") as file:
            data = file.read()
        count = len(data) // 512
        area = {"a": 4 * MIB, "gone": 24 * MIB, "broken": 48 * MIB}
        broken = bytearray(data)
        for at in range(2048, len(broken), 8192):  # superblock intact, everything behind it is noise
            broken[at:at + 4096] = os.urandom(len(broken[at:at + 4096]))
        slots = [metadata({"system_a": (1, 1), "vendor_a": (area["a"] // 512, count), "vendor_b": (area["gone"] // 512, count)}),
                 metadata({"vendor_a": (area["broken"] // 512, count), "vendor_b": (area["gone"] // 512, count)})]
        geometry = struct.pack("<II32sIII", 0x616C4467, 52, b"", 65536, 2, 4096).ljust(4096, b"\0")
        with open(f"{self.partitions}/super", "wb") as out:
            out.write(bytes(4096) + geometry * 2 + b"".join(slots) * 2)
            for name, content in ((area["a"], data), (area["gone"], os.urandom(MIB)), (area["broken"], broken)):
                out.seek(name)
                out.write(content)

    def boot(self, slot, files):
        first, second = gzip.compress(os.urandom(MIB)), gzip.compress(cpio({"system/bin/sh": b"sh", **files}))
        self.write(f"boot_{slot}", b"ANDROID!".ljust(4096, b"\0") + first + bytes(-len(first) % 4096) + second + os.urandom(65536))

    def android_is_gone(self):
        for name in {"super", "boot_a", "vbmeta_a", "vbmeta_system_a"} & set(os.listdir(self.partitions)):
            with open(f"{self.partitions}/{name}", "r+b") as out:
                size = out.seek(0, 2)
                out.seek(0)
                out.write(os.urandom(size))

    def command(self):
        link = ["--link", self.link] if self.link else []
        return [sys.executable, "-I", TOOL, "--stock", self.stock, "--store", self.store, *link, "--partitions",
                self.partitions, "--list", self.list, "--slot", "b"]

    def run(self, **options):
        return subprocess.run(self.command(), capture_output=True, text=True, check=False, **options)

    def complete(self, folder=None):
        """All files, right content and rights, nothing else."""
        folder = folder or self.link
        there = {os.path.relpath(os.path.join(at, name), folder) for at, _, names in os.walk(folder) for name in names}
        if there != set(self.files):
            return False
        for path, (data, _) in self.files.items():
            with open(f"{folder}/{path}", "rb") as file:
                if file.read() != data or os.stat(file.fileno()).st_mode & 0o777 != (0o755 if path.startswith("bin/") else 0o644):
                    return False
        return True

    def sums(self):
        result = {}
        for name in os.listdir(self.partitions):
            with open(f"{self.partitions}/{name}", "rb") as file:
                result[name] = hashlib.sha256(file.read()).hexdigest()
        return result


def case(function):
    work = tempfile.mkdtemp(prefix="stock-files-")
    print(function.__doc__)
    try:
        phone = Phone(work)
        before = phone.sums()
        changed = function(phone)
        if not changed:
            check("the partitions are as before", phone.sums() == before)
    finally:
        shutil.rmtree(work)


def everything_is_there(phone):
    """Everything is there, Android of another version"""
    result = phone.run()
    check("18 files, from the slot of Android, vbmeta from the slot of Linux", result.returncode == 0 and phone.complete(), result.stderr)
    check("kept with the data of Linux", os.path.realpath(phone.link) == os.path.realpath(phone.store))
    inode = os.stat(phone.store).st_ino
    result = phone.run()
    check("the second start copies nothing and says nothing", (os.stat(phone.store).st_ino, result.stderr, result.returncode) == (inode, "", 0))
    phone.android_is_gone()
    check("Android is deleted afterwards: still there", phone.run().returncode == 0 and phone.complete())
    with open(f"{phone.store}/vbmeta.img", "r+b") as file:
        file.write(b"x")
    result = phone.run()
    check("one file of the copy is damaged and its source is there: repaired", result.returncode == 0 and phone.complete(), result.stderr)
    with open(f"{phone.store}/lib64/libkeymaster41.so", "r+b") as file:
        file.write(b"x")
    result = phone.run()
    check("damaged and without a source: no link, and it says which", result.returncode == 1 and not os.path.lexists(phone.link)
          and result.stderr.count("not found on this phone") == 1 and "libkeymaster41.so" in result.stderr, result.stderr)
    return True


def one_file_is_wrong(phone):
    """One file is another one"""
    name = "lib64/libkeymaster_messages.so"
    phone.vendor({name: os.urandom(len(phone.files[name][0]))})
    result = phone.run()
    check("same size, other content: refused, named, nothing kept", result.returncode == 1 and name in result.stderr
          and result.stderr.count("not found on this phone") == 1 and os.listdir(phone.work + "/lib") == [] and not os.path.lexists(phone.link),
          result.stderr)
    phone.vendor({name: b"short"})
    check("shorter: refused", phone.run().returncode == 1 and not os.path.lexists(phone.link))
    phone.vendor({name: phone.files[name][0] + b"x"})
    check("longer: refused", phone.run().returncode == 1 and not os.path.lexists(phone.link))
    phone.vendor()
    check("the right one comes later: complete", phone.run().returncode == 0 and phone.complete())
    return True


def android_is_gone(phone):
    """Android was deleted before"""
    phone.android_is_gone()
    result = phone.run()
    check("no file but vbmeta, no link, no crash", result.returncode == 1 and result.stderr.count("not found on this phone") == 16
          and "Traceback" not in result.stderr and not os.path.lexists(phone.link), result.stderr)
    for name in ("super", "boot_a"):
        os.unlink(f"{phone.partitions}/{name}")
    result = phone.run()
    check("partitions that do not exist", result.returncode == 1 and "Traceback" not in result.stderr, result.stderr)
    for path, (data, _) in phone.files.items():
        os.makedirs(os.path.dirname(f"{phone.stock}/{path}"), exist_ok=True)
        with open(f"{phone.stock}/{path}", "wb") as out:
            out.write(data)
            os.fchmod(out.fileno(), 0o755 if path.startswith("bin/") else 0o644)
    result = phone.run()
    check("the installer brings them: taken from the stock data, no copy", result.returncode == 0 and phone.complete()
          and os.readlink(phone.link) == phone.stock and not os.path.exists(phone.store), result.stderr)
    os.unlink(f"{phone.stock}/vbmeta.img")
    result = phone.run()
    check("stock data with a gap: the gap is filled from the phone", result.returncode == 0 and phone.complete()
          and os.readlink(phone.link) == phone.store, result.stderr)
    shutil.copytree(phone.store, phone.stock, dirs_exist_ok=True)
    check("both: the stock data goes first", phone.run().returncode == 0 and os.readlink(phone.link) == phone.stock)
    return True


def power_fails(phone):
    """Interrupted at any moment"""
    check("undisturbed", phone.run().returncode == 0 and phone.complete())
    half = wrong = 0
    for i in range(60):
        shutil.rmtree(phone.store, ignore_errors=True)
        if os.path.lexists(phone.link):
            os.unlink(phone.link)
        process = subprocess.Popen(phone.command(), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        # as soon as that many files are in the copy
        while process.poll() is None and sum(len(names) for _, _, names in os.walk(phone.store + ".new")) < i % 20:
            pass
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        process.wait()
        half += os.path.exists(phone.store + ".new")
        wrong += os.path.lexists(phone.link) and not phone.complete() or os.path.exists(phone.store) and not phone.complete(phone.store)
        wrong += phone.run().returncode != 0 or not phone.complete() or os.path.exists(phone.store + ".new")
    check(f"60 times: never half a copy under the final name, complete afterwards ({half} within the copy)", wrong == 0 and half > 0, (wrong, half))
    # the copy was complete but had not got its name, and then Android went
    os.rename(phone.store, phone.store + ".new")
    phone.android_is_gone()
    check("a copy without its name is used when Android is gone", phone.run().returncode == 0 and phone.complete())
    return True


def disk_is_full(phone):
    """The disk is full"""
    # a limit for the size of a file is met in the same place, without root
    result = phone.run(preexec_fn=limit)
    check("no link, nothing left behind, no crash", result.returncode == 1 and "trying again" in result.stderr and "Traceback" not in result.stderr
          and os.listdir(phone.work + "/lib") == [] and not os.path.lexists(phone.link), result.stderr)
    check("space again: complete", phone.run().returncode == 0 and phone.complete())


def speaker(phone):
    """Speaker: no link, the stock data has other firmware beside it"""
    shutil.rmtree(phone.work)
    phone = Phone(phone.work, SPEAKER)
    phone.link = None
    os.makedirs(phone.stock)
    with open(f"{phone.stock}/other.bin", "wb") as out:
        out.write(b"other")
    before = phone.sums()
    result = phone.run()
    check("stock data of an earlier installer: both files taken from Android", result.returncode == 0 and phone.complete(phone.store), result.stderr)
    check("the partitions are as before", phone.sums() == before)
    phone.android_is_gone()
    result = phone.run()
    check("Android is deleted afterwards: still there, nothing said", (result.returncode, result.stderr) == (0, ""), result.stderr)
    for path in phone.files:
        os.rename(f"{phone.store}/{path}", f"{phone.stock}/{path}")
    os.rmdir(phone.store)
    result = phone.run()
    check("the installer brings them: no copy", (result.returncode, result.stderr) == (0, "") and not os.path.exists(phone.store), result.stderr)
    for path in phone.files:
        os.unlink(f"{phone.stock}/{path}")
    result = phone.run()
    check("nowhere: one line for each and one for all, no copy", result.returncode == 1 and result.stderr.count("\n") == 3
          and not os.path.exists(phone.store), result.stderr)
    return True


def limit():
    import resource
    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
    resource.setrlimit(resource.RLIMIT_FSIZE, (300000, 300000))


for test in (everything_is_there, one_file_is_wrong, android_is_gone, power_fails, disk_is_full, speaker):
    case(test)
print("failed:", failed)
sys.exit(failed != 0)
