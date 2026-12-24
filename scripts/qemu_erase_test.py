#!/usr/bin/env python3
"""
NeolyxOS - Erase and Start Over in NeolyxOS Rescue, in QEMU
(docs/kernel/proposals/installer.md, part A).

At once, on a machine each:
  erase     nothing happens before ERASE is typed; then accounts, settings,
            personal files and apps are gone, the raw disk holds none of the
            old text, and the next start opens Setup
  larger    the same on a disk with larger clusters
  files, space, accounts
            the power is cut while that part is worked on: the next start is
            still locked, or there is nothing personal left; then erasing
            again finishes the job

Every disk also holds private text in clusters that are in use without a file, as
a power cut during a delete leaves them (docs/kernel/proposals/fs-reclaim.md).

Usage: scripts/qemu_erase_test.py [--image FILE] [--out DIR] [--only NAMES]
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
Needs KVM and the same programs as qemu_browser_app_test.py.

Copyright (c) 2026 KetiveeAI
"""

import argparse
import mmap
import os
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_install_powercut_test as q  # noqa: E402
import qemu_browser_app_test as b  # noqa: E402
import qemu_rescue_test as r  # noqa: E402

TEXT = b"the personal text 4711"
SECRET = b"stand-in for the account file 0815"
ACCOUNTS = ("::/System/Security/accounts.nlc", "::/System/Security/accounts-backup.nlc")
SETUP = b"first-run Setup"
ITEM = 4                            # Erase and Start Over in Rescue's list


def lose(image):
    """A file as a power cut during its delete leaves it: the name is gone, the
    clusters or blocks are still in use. No file owns them, and they hold
    private text. On FAT32, and on NXFS in a partition."""
    if not has(image, "::/Users/Shared"):
        q.run("mmd", "-i", image, "::/Users/Shared")
    q.run("mcopy", "-o", "-i", image, "-", "::/Users/Shared/LOST.BIN", input=TEXT * 2000)
    with open(image, "r+b") as f, mmap.mmap(f.fileno(), 0) as m:
        nxfs = m[512:520] == b"EFI PART"
        name = b"LOST.BIN" if nxfs else b"LOST    BIN"
        at = m.find(name)
        if at < 0 or m.find(name, at + 1) >= 0:
            q.stop("the entry of the lost file cannot be told in the image")
        if nxfs:
            m[at - 12:at - 4] = bytes(8)    # no inode: a free record
        else:
            m[at] = 0xE5
    if has(image, "::/Users/Shared/LOST.BIN"):
        q.stop("the lost file still has its name")


def personal(image, work, notes=60, free=None):
    for d in ("::/Users/ana", "::/Users/ana/notes", "::/Users/ana/notes/deep", "::/System/Security",
              "::/Applications/Old.app"):
        q.run("mmd", "-i", image, d)
    lose(image)
    put = lambda path, text: q.run("mcopy", "-o", "-i", image, "-", path, input=text)
    for i in range(notes):
        put("::/Users/ana/notes/A longer name %02d.txt" % i, TEXT * 300)
    put("::/Users/ana/notes/deep/last.txt", TEXT)
    put("::/Users/Shared/shared.txt", TEXT)
    put("::/Applications/Old.app/manifest", TEXT)
    put("::/System/Config/app_policy.nlc", TEXT)
    for a in ACCOUNTS:
        put(a, SECRET * 9)
    put(b.MARKER, b"[setup]\naccount = \"ana\"\n")
    if free:                                # little to overwrite, so the machine can be slowed down
        have = int("".join(c for c in q.run("mdir", "-i", image, "::/").decode().rstrip().split("\n")[-1] if c.isdigit()))
        put("::/apps/ballast", bytes(have - free))
    return ()


def large_clusters(image, work):
    """The same files on a disk with 4 KB clusters, as disks above 260 MB have"""
    if q.partitioned(image):            # NXFS blocks are 4 KB on every disk
        return personal(image, work, 60, 64 << 20)
    files = os.path.join(work, "files")
    os.mkdir(files)
    q.run("mcopy", "-s", "-i", image, "::/*", files)
    os.remove(image)
    with open(image, "wb") as f:
        f.truncate(300 << 20)
    q.run("mkfs.fat", "-F", "32", "-s", "8", image)
    q.run("mcopy", "-s", "-i", image, *[os.path.join(files, n) for n in sorted(os.listdir(files))], "::/")
    return personal(image, work, 60, 64 << 20)


def has(image, path):
    return b.mtools_ok(image, path)


def files_left(image):
    names = q.run("mdir", "-/", "-b", "-i", image, "::/Users").decode().split("\n")
    return [n for n in names if n and n not in ("::/Users/", "::/Users/Shared/")]


def raw_has(image, text):
    with open(image, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
        return m.find(text) >= 0


def to_page(vm, check, out, name):
    if not r.enter(vm, r.RESCUE, check, out, name):
        return False
    time.sleep(0.5)
    for _ in range(ITEM):
        vm.key("down", 0.15)
    r.shot(vm, out, name + "-list")
    vm.key("ret", 0.4)
    return True


def start(vm):
    for c in "erase":
        vm.key(c, 0.12)
    vm.key("ret", 0)


def lost_space(image):
    """What a disk checker says about space without a file, "" when there is
    none. (On an NXFS disk fsck.fat is a stand-in that runs "nxfs check".)"""
    p = subprocess.run(["fsck.fat", "-n", image], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    lines = p.stdout.decode("latin1").splitlines()
    found = [l for l in lines if l.startswith(("Reclaimed", "LOST:"))]
    if not found and (p.returncode or not any("clusters" in l or "RESULT: CLEAN" in l for l in lines)):
        found = ["the check failed: " + " / ".join(lines[-3:])]
    return "; ".join(found)


def finish(vm, check, before=b""):
    """before: the log of a first erase that the power cut ended. When that one
    freed the lost space already, the second may find none."""
    if not check(vm.wait(b"[ERASE] done", 60), "everything is deleted"):
        return False
    time.sleep(0.4)
    check(b"[VFS] Freed lost space on /: blocks " in before + vm.text(), "space that no file owns was freed")
    check(b"disk not fully overwritten" not in vm.text(), "the free space is overwritten")
    return True


def next_start(vm, out, name):
    vm.kill()
    again = q.Vm(vm.image, os.path.join(out, name + "-next.log"), vm.work)
    again.work = vm.work
    again.wait(q.READY, 60)
    time.sleep(0.5)
    return again


def restart(vm, check):
    vm.key("ret", 0)
    end = time.time() + 15
    while time.time() < end and vm.p.poll() is None:
        time.sleep(0.1)
    return check(vm.p.poll() is not None, "Enter restarts the computer")


def is_new(vm, check, out, name):
    image = vm.image
    check(not files_left(image), "no personal file or folder is left")
    check(not any(has(image, p) for p in ACCOUNTS + (b.MARKER, "::/Applications/Old.app", "::/System/Config/app_policy.nlc")),
          "no account, setting or app is left")
    check(has(image, "::/Users/Shared") and has(image, "::/Library/Logs") and not has(image, "::/tmp/erase-fill.0"),
          "the empty folders are there, the filler is gone")
    check(has(image, "::/apps/Notes") and has(image, "::/System/Fonts/NXSans-Text.ttf"), "NeolyxOS itself is untouched")
    check(not raw_has(image, TEXT) and not raw_has(image, SECRET), "the raw disk holds none of the old text")
    lost = lost_space(image)
    check(not lost, "a disk checker finds no lost space" + (": " + lost if lost else ""))
    new = next_start(vm, out, name)
    check(SETUP in new.text(), "the next start opens Setup")
    r.shot(new, out, name + "-setup")
    new.kill()


def erase(vm, out, check):
    if not to_page(vm, check, out, "erase"):
        return
    r.shot(vm, out, "page")
    for _ in range(3):
        vm.key("ret", 0.15)
    for c in "yes":
        vm.key(c, 0.1)
    vm.key("ret", 0.3)
    vm.click(710, 603)                      # the Erase button, not usable yet
    check(b"[ERASE]" not in vm.text() and raw_has(vm.image, TEXT), "nothing happens without the word")
    for _ in range(3):
        vm.key("backspace", 0.1)
    for c in "erase":
        vm.key(c, 0.12)
    r.shot(vm, out, "typed")
    t = time.time()
    vm.click(710, 603)
    check(vm.wait(b"[ERASE] started", 5), "the Erase button starts it")
    vm.wait(b"[ERASE] Overwriting", 20)
    r.shot(vm, out, "working")
    vm.key("esc", 0)
    if not finish(vm, check):
        return
    q.log("erase: took %.1f s" % (time.time() - t))
    r.shot(vm, out, "done")
    if restart(vm, check):
        is_new(vm, check, out, "erase")


def cut_at(line, name, slow, notes=60, slower=None):
    def scenario(vm, out, check):
        if not to_page(vm, check, out, name):
            return
        vm.write_limit(slow)
        start(vm)
        if slower:                          # the last steps are a handful of writes
            vm.wait(slower, 40)
            vm.write_limit(4)
        if not check(vm.wait(line, 40), "the power is cut: " + line.decode()):
            return
        time.sleep(0.15)
        vm.kill()
        before = vm.text()
        left = files_left(vm.image)
        store = [has(vm.image, a) for a in ACCOUNTS]
        marker = has(vm.image, b.MARKER)
        q.log("%s: left: %d files, accounts %s, marker %s" % (name, len(left), store, marker))
        check(not left or (all(store) and marker), "while files are left the accounts lock the computer")
        again = next_start(vm, out, name + "-cut")
        text = again.text()
        check((SETUP in text) == (not any(store) and not marker) and b"[LOCK]" in text, "the next start is not open")
        r.shot(again, out, name + "-locked")
        again.kill()
        again = q.Vm(vm.image, os.path.join(out, name + "-again.log"), vm.work)
        again.work = vm.work
        try:
            if to_page(again, check, out, name + "-again"):
                start(again)
                if finish(again, check, before) and restart(again, check):
                    is_new(again, check, out, name)
        finally:
            again.kill()
    # NXFS fills 300 KB in one step, too fast to see
    scenario.prepare = lambda image, work: personal(image, work, notes, 6 << 20 if q.partitioned(image) else 300000)
    return scenario


def larger(vm, out, check):
    if not to_page(vm, check, out, "larger"):
        return
    t = time.time()
    start(vm)
    if finish(vm, check) and restart(vm, check):
        q.log("larger: 64 MB took %.1f s" % (time.time() - t))
        is_new(vm, check, out, "larger")


erase.prepare = personal
larger.prepare = large_clusters


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-erase"))
    ap.add_argument("--only", default="", help="names of scenarios, separated by commas")
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    if not has(a.image, "::/EFI/BOOT/instald.mrk"):
        q.stop("the image has no marker for the F2 menu (rebuild_image.sh)")
    jobs = [("erase", erase, False), ("larger", larger, False),
            ("files", cut_at(b"[ERASE] started", "files", 60), False),
            # The first filler file. "[ERASE] Overwriting" is not always printed:
            # Rescue names a phase only when a turn of its work ends in it.
            ("space", cut_at(b"Opened for writing: /tmp/", "space", 300), False),
            ("accounts", cut_at(b"Opened for writing: /System/Security/", "accounts", 300, 3, b"Created: /Users/Shared"), False)]
    if a.only:
        jobs = [j for j in jobs if j[0] in a.only.split(",")]
    return b.run_all(a.image, os.path.abspath(a.out), jobs)


if __name__ == "__main__":
    sys.exit(main())
