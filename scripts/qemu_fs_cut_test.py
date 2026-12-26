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
between two writes.

--cache N: the same work on a drive with a cache of its own, which loses or
reorders what it was not told to flush (scripts/lib/cache_disk.py). The machine
runs once; power cuts are then made from the recorded writes, about N in each
of two passes, the same number in each kind of step, and each disk is checked as above. With up to four
blocks in the cache every choice of lost blocks is tried. Some of the disks
(--boots) start again and are checked once more. The passes: a drive that writes
blocks of 4 KB whole or not at all, and one that does so with 512 bytes only.
On the second, NXFS can leave the entry of the very file that was being written
half old and half new (docs/filesystem/nxfs-as-root.md); that is counted, and
anything else is a failure. NXFS only: after a cut FAT may hold both names of a
renamed file, which fsck.fat calls damage; fat_powercut_test covers it.
As a control the same is done with single flushes left out: the test must
notice that in every kind of step, or it fails.

--speed: how long writing, reading, copying and deleting take, seen from
outside the machine, and how far the pointer falls behind during a long copy.

Usage: scripts/qemu_fs_cut_test.py [--image FILE] [--out DIR] [--cuts N] [--seed N] [--cache N] [--speed]
  --image FILE  neolyx.img (FAT) or a disk from scripts/make_gpt_image.sh
  --out DIR     serial logs and result.txt (default: build/qemu-fs-cut)
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.

One VM at a time, 1 GB of memory; it waits for other VMs to end before each
start. About 15 s for each cut; --cache 1000 takes about 4 minutes.
Needs what qemu_install_powercut_test.py needs.

Copyright (c) 2026 KetiveeAI
"""

import argparse
import bisect
import concurrent.futures
import multiprocessing
import os
import random
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(1, os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib"))
import cache_disk                       # noqa: E402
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

    def __init__(self, cache=False):
        self.cache = cache      # the drive has one: only a flush saves the log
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
                    self.log = max(self.log, a - 1) if a % 100000 != 1 and not self.cache else self.log
            else:
                self.open = None
                if what == "written":
                    self.files[a] = [sizes[a], c]
                    self.log = max(self.log, a - 1) if a % 100000 != 1 else self.log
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
            return (["cannot read the files: " + r.stdout.decode("latin1").strip()[:200]] if self.files or self.set or self.log else []), notes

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
        elif self.cache and self.log:
            # One run, so every line is known. What follows the last saved one
            # was not reported as saved: any part of it may be there.
            begin = self.log // 100000 * 100000 + 1
            want = b"".join(b"%d\n" % n for n in range(begin, self.log + 3))
            saved = want.index(b"%d\n" % self.log) + len(b"%d\n" % self.log)
            if log[:saved] != want[:saved]:
                bad.append("the log lost lines before %d" % self.log)
            elif not want.startswith(log):
                notes.append("the end of the log, not reported as saved, has the right length and wrong bytes")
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
    ready = False
    try:
        ready = vm.wait(q.READY, 90)
    finally:
        if not ready:
            vm.kill()
    if not ready:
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


# ============ A drive with a write cache ============

STEPS = ("write", "set", "move", "delete", "between steps")
JOB = {}            # what the workers need, passed on by fork


TORN = "the entry of the file being written half old, half new"


def look(image, work, text, out, block=4096):
    """(problems, notes, state of the volume) of a disk after a cut at @text"""
    damaged, state = volume_state(image, out)
    with open(out) as f:
        said = f.read()
    moving = "NOTE: a move was cut off" in said
    expected = Expected(cache=True)
    expected.read(text)
    bad, notes = expected.check(image, work)
    if damaged and block < 4096 and expected.open and expected.open[0] in ("write", "set"):
        what, number, _ = expected.open
        own = [DIR[2:] + x for x in (["/a/%d" % number, "/b/%d" % number] if what == "write" else ["/set.new"])]
        lines = [l for l in said.splitlines() if l.startswith("DAMAGE: ")]
        if lines and all(any(l.startswith("DAMAGE: %s: " % x) for x in own) for l in lines):
            damaged = False
            notes.append(TORN)
            bad = [x for x in bad if x != "the half-written file %d has bytes that were never written to it" % number]
    return (["the volume is damaged: " + state] if damaged else []) + bad, notes + ["a move for the next start to finish"] * moving, state


def cache_worker(job):
    """[(cut, problems, notes, state)] of some cuts"""
    cuts, block = job
    work = tempfile.mkdtemp(prefix="w-", dir=JOB["work"])
    try:
        return [(cut,) + look(image, work, JOB["text"][:JOB["log"][cut[0]][3]], os.path.join(work, "check.txt"), block)
                for cut, image in cache_disk.states(JOB["first"], JOB["log"], JOB["record"], cuts, work, block)]
    finally:
        shutil.rmtree(work, ignore_errors=True)


def cache_cuts(cuts, block):
    if not cuts:
        return []
    cuts = sorted(cuts, key=lambda c: c[0])
    n = min(8, max(1, (os.cpu_count() or 2) // 2), len(cuts))
    size = -(-len(cuts) // n)
    with concurrent.futures.ProcessPoolExecutor(n, multiprocessing.get_context("fork")) as pool:
        try:
            return [x for part in pool.map(cache_worker, [(cuts[i:i + size], block) for i in range(0, len(cuts), size)]) for x in part]
        except BaseException:
            for p in multiprocessing.active_children():     # else it waits for all of their work
                p.kill()
            raise


def choices(count, rng):
    """Which of @count cached blocks reached the disk, as bit masks; never all"""
    full = (1 << count) - 1
    if count <= 4:
        return list(range(full))
    out = {0, 1 << (count - 1), full - 1}       # none, only the newest, all but the oldest
    while len(out) < 6:
        share = rng.choice((0.15, 0.5, 0.85))
        out.add(sum(1 << i for i in range(count) if rng.random() < share) if count else 0)
    return [m for m in out if m != full]


def pick_cuts(places, log, block, share, rng, missing=None):
    """About @share cuts at places drawn from @places. @missing: the flushes
    one of which was left out, the last one before each place; only where that
    flush belongs to the same step."""
    cuts, places = [], list(places)
    rng.shuffle(places)
    for k in places:
        if len(cuts) >= share:
            break
        gone = None
        if missing is not None:
            gone = bisect.bisect_left(missing, k) - 1
            if gone < 0:
                continue
            gone = missing[gone]
            if JOB["step"][gone] != JOB["step"][k]:
                continue
        _, cached = cache_disk.cache_at(log, k, block, gone)
        masks = choices(len(cached), rng)
        if gone is not None:
            # What only the missing flush makes possible: something before it is lost, something after it is there
            old = len(cached) - len(cache_disk.cache_at(log, k, block)[1])
            masks = [m for m in masks if m & ((1 << old) - 1) != (1 << old) - 1 and m >> old]
        cuts += [(k, m, gone) for m in masks]
    return cuts


def summary(found):
    return ", ".join("%s %d" % (s, sum(1 for x in found if JOB["step"][x[0][0]] == s)) for s in STEPS)


def cache_test(a, work):
    image = prepare(a.image, work, b"c" + bytes([48 + a.seed % 10]))
    first, record = os.path.join(work, "first.img"), os.path.join(work, "record")
    cache_disk.copy(image, first)
    serial = os.path.join(a.out, "work.log")
    open(serial, "wb").close()
    result = [os.path.basename(a.image) + ", NXFS"]
    failures, vm = [], None
    disk = cache_disk.CacheDisk(image, serial, record)
    try:
        vm, took = start(disk.url, serial, work)
        if not vm:
            failures.append("the desktop does not start")
        elif not b.drawer_start(vm, "/apps/fswork") or not vm.wait(b"[FSWORK] write", 20):
            failures.append("the work did not begin")
        else:
            time.sleep(a.work - 2)
            before = len(LINE.findall(vm.text()))
            time.sleep(2)
            if vm.p.poll() is not None or len(LINE.findall(vm.text())) == before:
                failures.append("the work stopped before the end")
    finally:
        disk.ended = True
        if vm:
            vm.kill()
        disk.close()
    if disk.error:
        failures.append(disk.error)
    if failures:
        return result, failures
    text, log = vm.text(), disk.log
    said = re.findall(rb"(\[FSWORK\] FAIL[^\r\n]*|KERNEL EXCEPTION|\[NXFS\] ERROR[^\r\n]*|\[AHCI\] Flush (?:failed|timeout)[^\r\n]*)", text)
    if said:
        failures.append("the work failed: %r" % said[:3])

    # The step each command belongs to, by what had been said before it
    lines = [(m.end(), m[1].decode() if m[1] in (b"write", b"set", b"move", b"delete") else STEPS[-1]) for m in LINE.finditer(text)]
    ends = [e for e, _ in lines]
    step = {}
    for k, x in enumerate(log):
        i = bisect.bisect_right(ends, x[3]) - 1
        if i >= 0:
            step[k] = lines[i][1]
    flushes = [k for k in step if log[k][0] == cache_disk.FLUSH]
    result.append("%d s of work: %d reported steps, %d writes, %d flushes" % (a.work, len(lines), len(step) - len(flushes), len(flushes)))
    if not flushes:
        return result, failures + ["the system never told the drive to write its cache"]
    # Only where the drive has something in its cache
    places = {s: [k for k in step if step[k] == s and log[k - 1][0] != cache_disk.FLUSH] for s in STEPS}
    JOB.update(first=first, log=log, record=record, text=text, work=work, step=step)
    rng, share, notes, good_cuts = random.Random(a.seed), max(1, a.cache // len(STEPS)), {}, []
    for block in (4096, 512):
        found = cache_cuts([c for s in STEPS for c in pick_cuts(places[s], log, block, share, rng)], block)
        bad = [x for x in found if x[1]]
        result.append("drive with %d-byte blocks: %d power cuts, each losing something from the cache (%s): %d left a damaged or missing file or volume" %
                      (block, len(found), summary(found), len(bad)))
        failures += ["%d-byte blocks, cut in %s before command %d, blocks kept %x: %s" % (block, step[c[0]], c[0], c[1], "; ".join(p[:3])) for c, p, _, _ in bad[:10]]
        if bad:
            cut = bad[0][0]
            for _, path in cache_disk.states(first, log, record, [cut], work, block):
                cache_disk.copy(path, os.path.join(a.out, "bad-%d-%d-%x.img" % (block, cut[0], cut[1] & 0xFFFFFFFF)))
        for s in STEPS:
            if sum(1 for x in found if step[x[0][0]] == s) < min(share, 10):
                failures.append("too few cuts in %s: more work is needed" % s)
        for x in found:
            for t in x[2] + ["lost space"] * x[3].upper().startswith("LOST"):
                t = "%d-byte blocks: %s" % (block, re.sub(r"\d+ of \d+ bytes", "partly there", t))
                notes[t] = notes.get(t, 0) + 1
        good_cuts += [(block, x) for x in found if not x[1]]
    result += ["%d times with %s" % (c, t) for t, c in sorted(notes.items())]
    if not any("a move for" in t for t in notes):
        failures.append("no cut left a move for the next start to finish")

    control = cache_cuts([c for s in STEPS for c in pick_cuts([k for k in step if step[k] == s], log, 4096, max(20, share // 2), rng, flushes)], 4096)
    noticed = [x for x in control if x[1]]
    result.append("control, one flush left out: %d cuts (%s), damage found in %d (%s)" % (len(control), summary(control), len(noticed), summary(noticed)))
    for s in STEPS[:4]:
        if not any(step[x[0][0]] == s for x in noticed):
            failures.append("the control found nothing in %s: this test would not notice a missing flush there" % s)

    # Start some of them: with a move to finish, with a torn entry, with lost space, any
    groups = [[x for x in good_cuts if any("a move for" in t for t in x[1][2])],
              [x for x in good_cuts if TORN in x[1][2]],
              [x for x in good_cuts if x[1][3].upper().startswith("LOST")], good_cuts]
    pick = [rng.choice(groups[i % 4] or good_cuts) for i in range(a.boots)] if good_cuts else []
    good = 0
    for i, (block, (cut, _, _, _)) in enumerate(pick):
        for _, path in cache_disk.states(first, log, record, [cut], work, block):
            again = os.path.join(a.out, "again-%02d.log" % i)
            name = "cut in %s before command %d, blocks kept %x" % (step[cut[0]], cut[0], cut[1])
            vm, took = start(path, again, work)
            if not vm:
                failures.append("does not start: " + name)
                continue
            try:
                time.sleep(2)
            finally:
                vm.kill()
            problems, left, state = look(path, work, text[:log[cut[0]][3]], os.path.join(a.out, "again-%02d.txt" % i), block)
            problems += [t for t in left if "a move for" in t or "both names" in t]     # the start should have finished it
            problems += ["it said " + m.decode("latin1") for m in re.findall(rb"KERNEL EXCEPTION|\[NXFS\] ERROR[^\r\n]*", vm.text())[:3]]
            q.log("start %d, %s: %.1f s, volume %s%s" % (i, name, took, state, "".join("; FAIL " + p for p in problems)))
            failures += ["after a new start, %s: %s" % (name, p) for p in problems]
            good += not problems
    result.append("%d of %d disks started again, with every saved file whole" % (good, len(pick)))
    return result, failures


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
    ap.add_argument("--cache", type=int, default=0, metavar="N", help="twice N cuts on a drive with a write cache")
    ap.add_argument("--work", type=int, default=30, help="with --cache: seconds of work to record")
    ap.add_argument("--boots", type=int, default=6, help="with --cache: how many of the disks to start again")
    ap.add_argument("--speed", action="store_true")
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    if not 1 <= a.cuts <= 70:
        q.stop("--cuts must be 1 to 70")
    if (a.cache and not 200 <= a.cache <= 20000) or not 0 <= a.boots <= 50 or not 5 <= a.work <= 120 or (a.cache and a.speed):
        q.stop("--cache is 200 to 20000, --boots up to 50, --work 5 to 120, and --cache and --speed are two tests")
    if a.cache and not q.partitioned(a.image):
        q.stop("--cache needs an NXFS disk, from scripts/make_gpt_image.sh")
    os.environ["NEOLYX_VMS"] = "1"
    a.out = os.path.abspath(a.out)
    os.makedirs(a.out, exist_ok=True)
    for name in os.listdir(a.out):      # an earlier run's
        if name == "result.txt" or re.fullmatch(r"bad-[0-9a-f-]+\.img", name):
            os.remove(os.path.join(a.out, name))
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(2))       # so that the machine and the files go too
    if q.partitioned(a.image):      # mtools commands and fsck.fat for NXFS
        os.environ["PATH"] = os.path.join(q.ROOT, "scripts/lib/nxfs-tools") + os.pathsep + os.environ["PATH"]
    work = tempfile.mkdtemp(prefix="work-", dir=a.out)
    try:
        result, failures = (speed_test if a.speed else cache_test if a.cache else cut_test)(a, work)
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
