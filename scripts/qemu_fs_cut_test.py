#!/usr/bin/env python3
"""
NeolyxOS - the disk survives losing the power at any moment; and disk speed.

Default: a program on the desktop (tests/userland/fswork) works on files
without end: whole new files, a settings file replaced again and again, a
growing log, moves between folders, deletes. QEMU is killed with SIGKILL at a
random moment, --cuts times, on one and the same disk. After each cut:
  - the volume is checked with nothing repaired (tools/nxfs on NXFS,
    fsck.fat on FAT);
  - every file the program had reported as on the disk is there, whole, once;
  - the settings file is a whole one, not older than the last one reported;
  - the log has lost nothing but its end.
Then the same disk starts again: the desktop must come up and the work go on.
QEMU's writes survive its death in the order they were made, so this is a cut
between two writes. What a drive with its own cache may lose on top of that is
tested on the build machine (nxfs_test, *_powercut_*test).

--speed: how long writing, reading, copying and deleting take, seen from
outside the machine, and how far the pointer falls behind during a long copy.

Usage: scripts/qemu_fs_cut_test.py [--image FILE] [--out DIR] [--cuts N] [--seed N] [--speed]
  --image FILE  neolyx.img (FAT) or a disk from scripts/make_gpt_image.sh
  --out DIR     serial logs and result.txt (default: build/qemu-fs-cut)
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.

One VM at a time, 1 GB of memory; it waits for other VMs to end before each
start. About 15 s for each cut.
Needs what qemu_install_powercut_test.py needs.

Copyright (c) 2026 KetiveeAI
"""

import argparse
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_browser_app_test as b       # noqa: E402
import qemu_install_powercut_test as q  # noqa: E402

DIR = "::/Users/Shared/fswork"
LINE = re.compile(rb"\[FSWORK\] ([a-z-]+) (\d+) (\d+)\r?\n")


def content(number, size):
    """As pattern() and fill() in fswork.c"""
    key = (number * 85 ^ (number >> 8) * 13) & 0xFF
    page = [bytes(((p ^ (p >> 8) * 31 ^ hi * 7 ^ key) & 0xFF) for p in range(65536)) for hi in range(size // 65536 + 1)]
    return (struct.pack("<II", number, size) + b"".join(page)[8:])[:size]


def prepare(source, work, mode):
    image = os.path.join(work, "disk.img")
    b.make_image(source, work, "disk.img", False)
    q.run("make", "-s", "-C", os.path.join(q.ROOT, "tests/userland/fswork"))
    q.run("mcopy", "-o", "-i", image, os.path.join(q.ROOT, "tests/userland/fswork/fswork"), "::/apps/fswork")
    set_mode(image, mode)
    return image


def set_mode(image, mode):
    q.run("mcopy", "-o", "-i", image, "-", "::/Users/Shared/fswork.mode", input=mode)


def volume_state(image, out):
    """(damaged, one line about it)"""
    said = subprocess.run(["fsck.fat", "-n", image], stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout.decode("latin1")
    with open(out, "w") as f:
        f.write(said)
    if q.partitioned(image):
        line = next((l for l in said.splitlines() if l.startswith("RESULT: ")), "RESULT: none")
        return not line.startswith(("RESULT: CLEAN", "RESULT: LOST SPACE")), \
            line[8:] + "".join(", " + l.split(" are ")[0][6:] for l in said.splitlines() if l.startswith("LOST: "))
    bad = [w for w in ("share clusters", "Bad", "bad cluster", "Truncat", "does point to", "Start cluster", "Contains a free") if w in said]
    # "cluster chain length is > N": clusters added before the size was written,
    # so only space is lost; a chain shorter than its file has no ">"
    if "Truncat" in bad and not re.search(r"cluster chain length is [^>]", said):
        bad.remove("Truncat")
    lost = re.search(r"Reclaimed (\d+) unused", said)
    return bool(bad), ", ".join(bad) or ("lost %s clusters" % lost[1] if lost else "clean")


class Expected:
    """What must be on the disk, from what the program reported"""

    def __init__(self):
        self.files = {}         # number -> [size, folder index]
        self.set = 0
        self.log = 0            # the newest number whose line must be in the log
        self.open = None        # the step a cut interrupted: (what, number, value)

    def read(self, serial):
        self.open, sizes = None, {}
        for what, a, c in LINE.findall(serial):
            what, a, c = what.decode(), int(a), int(c)
            if what in ("write", "set", "move", "delete"):
                self.open = (what, a, c)
                if what == "write":
                    sizes[a] = c
                    self.log = max(self.log, a - 1) if a % 100000 != 1 else self.log
            else:
                self.open = None
                if what == "written":
                    self.files[a] = [sizes[a], c]
                elif what == "set-done":
                    self.set = a
                elif what == "moved":
                    self.files[a][1] = c
                elif what == "deleted":
                    self.files.pop(a, None)

    def check(self, image, work):
        """Compares the disk with it; returns (problems, notes)"""
        bad, notes = [], []
        there = os.path.join(work, "read")
        shutil.rmtree(there, ignore_errors=True)
        os.mkdir(there)
        r = subprocess.run(["mcopy", "-s", "-n", "-i", image, DIR, there + "/"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        top = os.path.join(there, "fswork")
        if r.returncode != 0 or not os.path.isdir(top):
            return (["cannot read the files: " + r.stdout.decode("latin1").strip()[:200]] if self.files else []), notes

        def load(*path):
            try:
                with open(os.path.join(top, *path), "rb") as f:
                    return f.read()
            except FileNotFoundError:
                return None

        what, number, value = self.open or ("", 0, 0)
        for n, (size, side) in sorted(self.files.items()):
            got = [load("ab"[k], str(n)) for k in (0, 1)]
            places = [k for k in (0, 1) if got[k] is not None]
            want = content(n, size)
            if n == number and what == "delete":
                if not places:
                    continue
            elif n == number and what == "move":
                if len(places) == 2:
                    notes.append("a file being moved has both names")
            elif places != [side]:
                bad.append("file %d is in %s, not only in %s" % (n, ["ab"[k] for k in places] or "no folder", "ab"[side]))
            if not places:
                bad.append("file %d is gone" % n)
            bad += ["file %d in %s has wrong bytes (%d of %d)" % (n, "ab"[k], len(got[k]), size) for k in places if got[k] != want]
        known = set(self.files) | {number}
        for side in "ab":
            folder = os.path.join(top, side)
            for name in os.listdir(folder) if os.path.isdir(folder) else ():
                if name == "A folder with a long name":
                    continue
                if not name.isdigit() or int(name) not in known:
                    bad.append("unexpected in %s: %s" % (side, name))
                elif int(name) == number and what == "write":
                    got, want = load(side, name), content(number, value)
                    if got != want[:len(got)]:
                        bad.append("the half-written file %d has bytes that were never written to it" % number)
                    notes.append("a half-written file, %d of %d bytes" % (len(got), value))
        # What the old/new dance leaves: the newest whole one of the three names
        whole = {}
        for name in ("set", "set.old", "set.new"):
            data = load(name)
            if data and len(data) >= 8:
                n = struct.unpack_from("<I", data)[0]
                if data == content(n, 600):
                    whole[name] = n
                elif name != "set.new":
                    bad.append(name + " is not whole")
        if self.set and whole.get("set", 0) < self.set and what != "set":
            bad.append("settings: %d reported saved, on the disk %r" % (self.set, whole))
        if self.set and max(whole.values(), default=0) < self.set:
            bad.append("settings lost: %r, saved %d" % (whole, self.set))
        if "set" not in whole and self.set:
            notes.append("settings only under " + "/".join(sorted(whole)))
        log = load("log") or b""
        lines = log.split(b"\n")
        if any(not l.isdigit() for l in lines[:-1]) or (self.log and str(self.log).encode() not in lines[:-1]):
            bad.append("the log is damaged or short, up to %d expected" % self.log)
        return bad, notes

    def settle(self, image, work):
        """Take over what the interrupted step left as the new truth"""
        if not self.open:
            return
        what, number, value = self.open
        got = [k for k in (0, 1) if os.path.isfile(os.path.join(work, "read/fswork", "ab"[k], str(number)))]
        if what == "delete" and not got:
            self.files.pop(number, None)
        elif what == "write" or len(got) == 2:
            for k in got[0 if what == "write" else 1:]:     # drop it: later cuts look at whole files only
                q.run("mdel", "-i", image, "%s/%s/%d" % (DIR, "ab"[k], number))
        if what == "move" and got:
            self.files[number][1] = got[0]


def start(image, serial, work):
    vm = q.Vm(image, serial, work)
    if not vm.wait(q.READY, 90):
        vm.kill()
        return None, 0
    return vm, time.time() - vm.started


def cut_test(a, work):
    image = prepare(a.image, work, b"c0")
    expected, failures, notes, done = Expected(), [], {}, 0
    rng = random.Random(a.seed)
    boots, states = [], []
    for n in range(a.cuts):
        set_mode(image, b"c" + bytes([48 + n]))       # a new number range for every start
        serial = os.path.join(a.out, "cut-%02d.log" % n)
        vm, took = start(image, serial, work)
        if not vm:
            failures.append("cut %d: the desktop does not start" % n)
            break
        boots.append(took)
        try:
            if not b.drawer_start(vm, "/apps/fswork") or not vm.wait(b"[FSWORK] write", 20):
                failures.append("start %d: the work did not begin" % n)
                break
            time.sleep(rng.uniform(0.1, a.longest))
        finally:
            vm.kill()
        text = vm.text()
        if b"[FSWORK] FAIL" in text or b"KERNEL EXCEPTION" in text:
            failures.append("start %d: the work failed: %s" % (n, re.findall(rb"\[FSWORK\] FAIL[^\r\n]*", text)))
        done += len(LINE.findall(text))
        damaged, state = volume_state(image, os.path.join(a.out, "check-%02d.txt" % n))
        states.append(state)
        expected.read(text)
        bad, note = expected.check(image, work)
        if damaged:
            bad.append("the volume is damaged: " + state)
        for x in note:
            x = re.sub(r"\d+ of \d+ bytes", "partly there", x)
            notes[x] = notes.get(x, 0) + 1
        q.log("cut %d in %s: %d files, volume %s%s%s" % (n, expected.open and expected.open[0] or "between steps", len(expected.files), state,
              "".join("; " + x for x in note), "".join("; FAIL " + x for x in bad)))
        failures += ["cut %d: %s" % (n, x) for x in bad]
        if bad:
            shutil.copyfile(image, os.path.join(a.out, "bad-%02d.img" % n))
            break
        expected.settle(image, work)
    vm, took = start(image, os.path.join(a.out, "last.log"), work)
    if vm:
        vm.kill()
    else:
        failures.append("the disk does not start any more")
    return ["%d cuts, %d reported steps, starts %.1f to %.1f s" % (len(states), done, min(boots, default=0), max(boots, default=0)),
            "volume after the last cut: " + (states[-1] if states else "-")] + \
           ["%d times %s" % (c, x) for x, c in sorted(notes.items())], failures


# ============ Speed ============

def screen(vm, work):
    path = os.path.join(work, "screen.ppm")
    vm.cmd("screendump " + path, 0)
    with open(path, "rb") as f:
        f.readline()
        w = int(f.readline().split()[0])
        f.readline()
        return w, f.read()


def spot(shot, x, y):
    w, data = shot
    return b"".join(data[(r * w + x) * 3:(r * w + x + 12) * 3] for r in range(y, y + 12))


PLACE = (300, 200)


def place_pointer(vm, work):
    """Pointer to PLACE; False when the picture changes there on its own"""
    for _ in range(8):
        vm.cmd("mouse_move -200 -200")
    for _ in range(5):
        vm.cmd("mouse_move 60 40", 0.02)
    time.sleep(0.5)
    first = [spot(screen(vm, work), 300, y) for y in (200, 260)]
    time.sleep(1)
    return first == [spot(screen(vm, work), 300, y) for y in (200, 260)] and first[0] != first[1]


def pointer_lag(vm, work, seconds, until=None):
    """Moves the pointer up and down 60 pixels at the left of the screen and
    looks how long the picture takes to follow. Longest and median, in s.
    The pointer must be at PLACE before."""
    lags, end, (x, at) = [], time.time() + seconds, PLACE
    while time.time() < end and not (until and until in vm.text()):
        new = 260 if at == 200 else 200
        before = spot(screen(vm, work), x, new)
        t = time.time()
        vm.cmd("mouse_move 0 %d" % (new - at), 0)
        while spot(screen(vm, work), x, new) == before:
            if time.time() - t > 10:
                return None
        lags.append(time.time() - t)
        at = new
        time.sleep(0.03)
    lags.sort()
    return (lags[-1], lags[len(lags) // 2], len(lags)) if lags else None


def speed_test(a, work):
    image = prepare(a.image, work, b"b")
    serial = os.path.join(a.out, "speed.log")
    vm, took = start(image, serial, work)
    if not vm:
        return [], ["the desktop does not start"]
    result, failures = ["start to desktop %.1f s" % took], []
    try:
        time.sleep(3)
        lag = pointer_lag(vm, work, 5) if place_pointer(vm, work) else None
        result.append("pointer, nothing else going on: %s" % ("not measured" if not lag else "at most %.2f s behind, usually %.2f s (%d moves)" % lag))
        if not b.drawer_start(vm, "/apps/fswork"):
            return result, ["the work did not begin"]
        still = place_pointer(vm, work)
        begun, end, lag = {}, time.time() + 900, None
        while time.time() < end and b"[FSWORK] RESULT" not in vm.text():
            now, text = time.time(), vm.text()
            for m in re.finditer(rb"\[FSWORK\] (begin|end) ([a-z-]+) (\d+) (\d+)", text):
                k = (m[2], m[3])
                if m[1] == b"begin" and k not in begun:
                    begun[k] = now
                    if m[2] == b"copy" and still:
                        lag = pointer_lag(vm, work, 600, b"[FSWORK] end copy")
                elif m[1] == b"end" and (b"done",) + k not in begun:
                    begun[(b"done",) + k] = now
                    result.append("%s (%s %s): %.2f s" % (m[2].decode(), m[3].decode(), m[4].decode(), time.time() - begun[k]))
            time.sleep(0.003)
        result.append("pointer during the copy: %s" % ("not measured" if not lag else "at most %.2f s behind, usually %.2f s (%d moves)" % lag))
        if b"[FSWORK] RESULT: PASS" not in vm.text():
            failures.append("the timed work did not pass")
    finally:
        vm.kill()
    damaged, state = volume_state(image, os.path.join(a.out, "check-speed.txt"))
    result.append("volume: " + state)
    if damaged:
        failures.append("the volume is damaged: " + state)
    return result, failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-fs-cut"))
    ap.add_argument("--cuts", type=int, default=40)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--longest", type=float, default=6, help="longest work before a cut, in seconds")
    ap.add_argument("--speed", action="store_true")
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    if not 1 <= a.cuts <= 70:
        q.stop("--cuts must be 1 to 70")
    os.environ["NEOLYX_VMS"] = "1"
    a.out = os.path.abspath(a.out)
    os.makedirs(a.out, exist_ok=True)
    if q.partitioned(a.image):      # mtools commands and fsck.fat for NXFS
        os.environ["PATH"] = os.path.join(q.ROOT, "scripts/lib/nxfs-tools") + os.pathsep + os.environ["PATH"]
    work = tempfile.mkdtemp(prefix="work-", dir=a.out)
    try:
        result, failures = (speed_test if a.speed else cut_test)(a, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    lines = result + ["FAIL " + x for x in failures] + ["RESULT: " + ("FAIL" if failures else "PASS")]
    with open(os.path.join(a.out, "result.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    for l in lines:
        q.log(l)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
