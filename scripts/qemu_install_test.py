#!/usr/bin/env python3
"""
NeolyxOS - installing on another disk, end to end
(docs/kernel/proposals/installer.md).

One machine after the other, on throwaway disk images:
  install   from a copy of neolyx.img (AHCI port 0) through the boot menu's
            installer to an empty disk (port 1). Esc and a wrong word erase
            nothing. Personal files, accounts and settings are not copied.
            sgdisk and fsck.fat find nothing wrong on the new disk.
  cuts      copies of the new disk from several moments of that installation,
            as if the power had failed there: none of them starts NeolyxOS
  setup     only the new disk: Setup, an account, a note saved in Notes
  restart   only the new disk, now on port 3: sign in, the note is there
  both      both disks: the one the firmware starts is the one that is used,
            once each way round
The image given is never changed.

Usage: scripts/qemu_install_test.py [--image FILE] [--out DIR] [--keep]
  --image FILE  image from build_all.sh and rebuild_image.sh
  --out DIR     serial logs, screens, disks (default: build/qemu-install)
  --keep        keep the installed disk as DIR/new.img
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
Needs KVM, OVMF, mtools, sgdisk (gdisk), fsck.fat (dosfstools), gcc.

Copyright (c) 2026 KetiveeAI
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_install_powercut_test as q  # noqa: E402
import qemu_browser_app_test as b  # noqa: E402

DISK_SIZE = 17 * 10 ** 9                # just above the smallest allowed
ESP_FIRST, ESP_SECTORS = 2048, 1048576  # the disk contract
NAME = "Test User"
PASSWORD = "Neolyx-Beta7"               # test value for these throwaway machines only
NOTE = "quokka 4711"
KERNEL = b"NeolyxOS"                    # nothing of ours is on the serial line before this
# Moments of an installation: a log line, and seconds after it
CUTS = [("erasing", b"[INSTALL] Erasing the disk", 0.1), ("copying", b"[INSTALL] Copying NeolyxOS", 0.1),
        ("copied-half", b"[INSTALL] Copying NeolyxOS", 1.0), ("checking", b"[INSTALL] Checking the new disk", 0.1)]

bad = []


def check(ok, what):
    q.log(("ok    " if ok else "FAIL  ") + what)
    if not ok:
        bad.append(what)
    return ok


def machine(*args, **kw):
    """Starts a virtual machine when no other runs: one at a time on this computer"""
    end, told = time.time() + 1800, False
    while subprocess.run(["pgrep", "-x", "qemu-system-x86"], stdout=subprocess.DEVNULL).returncode == 0:
        if not told:
            q.log("another QEMU is running; waiting up to 30 minutes")
            told = True
        if time.time() > end:
            raise RuntimeError("another QEMU is still running")
        time.sleep(0.1)
    return q.Vm(*args, **kw)


def shot(vm, out, name):
    vm.cmd("screendump " + os.path.join(out, name + ".ppm"), 0.3)


def typed(vm, text):
    for c in text:
        vm.key({" ": "spc", "-": "minus"}.get(c, "shift-" + c.lower() if c.isupper() else c), 0.08)


def wait_new(vm, what, seconds, since):
    """Like Vm.wait, for what is logged after the first `since` bytes"""
    end = time.time() + seconds
    while time.time() < end:
        if what in vm.text()[since:]:
            return True
        if vm.p.poll() is not None:
            return False
        time.sleep(0.1)
    return False


def second(disk, port, bootindex):
    return ("-nic", "none", "-drive", "file=%s,format=raw,if=none,id=second" % disk,
            "-device", "ide-hd,drive=second,bus=ahci0.%d,bootindex=%d" % (port, bootindex))


def used(disk):
    return os.stat(disk).st_blocks


# ---- What is on the new disk ----

def geometry(disk):
    info = q.run("sgdisk", "--info=2", disk).decode()
    first, last = (int(l.split(":")[1].split()[0]) for l in info.splitlines()
                   if l.startswith(("First sector", "Last sector")))
    return first, last - first + 1


def nxfs(tool, disk, what, path):
    first, count = geometry(disk)
    to = ["-"] if what == "get" else []         # a file goes to standard output
    r = subprocess.run([tool, "-o", str(first * 512), "-s", str(count * 512), what, disk, path] + to,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return r.returncode, r.stdout


def check_disk(tool, disk, work):
    check(b"No problems found" in q.run("sgdisk", "--verify", disk), "sgdisk finds no problem in the partition table")
    esp = os.path.join(work, "esp.img")
    q.run("dd", "if=" + disk, "of=" + esp, "bs=1M", "skip=1", "count=%d" % (ESP_SECTORS // 2048), "conv=sparse")
    r = subprocess.run(["fsck.fat", "-n", esp], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    check(r.returncode == 0, "fsck.fat finds no problem on the EFI partition")
    files = q.run("mdir", "-b", "-/", "-i", esp, "::/").decode().upper()
    check(all(f in files for f in ("BOOTX64.EFI", "KERNEL.BIN", "DESKTOP.ELF")) and "BOOTX64.NEW" not in files,
          "it holds the loader, the kernel and the desktop")
    os.remove(esp)
    r = subprocess.run([tool, "check", disk], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    check(r.returncode == 0, "tools/nxfs finds no damage and no lost space on the system partition")
    rc, apps = nxfs(tool, disk, "ls", "/apps")
    check(rc == 0 and b"Notes" in apps, "the system partition holds the apps")
    rc, users = nxfs(tool, disk, "ls", "/Users")
    rc2, _ = nxfs(tool, disk, "get", "/System/Config/setup_complete.nlc")
    check(rc == 0 and b"ana" not in users and rc2 != 0, "no personal files and no settings were copied")


# ---- Installing ----

def prepare(image):
    """An install disk that was used: a person's files are on it"""
    for d in ("::/Users", "::/Users/ana"):
        if not b.mtools_ok(image, d):
            q.run("mmd", "-i", image, d)
    q.run("mcopy", "-o", "-i", image, "-", "::/Users/ana/secret.txt", input=b"the personal text 4711\n")


def cut(vm, disk, copy):
    """The disk as it is at this moment"""
    vm.cmd("stop", 0)
    q.run("cp", "--sparse=always", "--reflink=auto", disk, copy)
    vm.cmd("cont", 0)


def install(image, disk, disks, out, tool):
    prepare(image)
    vm = machine(image, os.path.join(out, "install.log"), out, second(disk, 1, 2))
    copies = []
    try:
        if not check(b.open_boot_menu(vm), "F2 shows the boot menu"):
            return None
        empty = used(disk)
        b.pick(vm, 3)
        shot(vm, out, "options")
        vm.key("down", 0.2)
        vm.key("ret", 0.5)
        if not check(vm.wait(b"STATE: Welcome", 5), "the menu starts the installer"):
            return None
        shot(vm, out, "1-welcome")
        vm.key("esc", 0.5)
        check(vm.wait(b"[BOOT] Installer cancelled", 5), "Esc leaves it")
        vm.key("ret", 0.5)
        vm.key("ret", 0.5)
        check(vm.wait(b"STATE: Disk selection", 5), "Enter goes on to the disks")
        shot(vm, out, "2-disks")
        vm.key("up", 0.3)
        shot(vm, out, "2-disk-in-use")
        vm.key("ret", 0.5)
        check(b"STATE: Summary" not in vm.text(), "the disk in use cannot be chosen")
        vm.key("down", 0.3)
        vm.key("ret", 0.5)
        check(vm.wait(b"STATE: Summary", 5), "the empty disk can")
        shot(vm, out, "3-summary")
        vm.key("ret", 0.5)
        typed(vm, "yes")
        vm.key("ret", 0.5)
        check(vm.wait(b"STATE: Typed confirmation", 5) and b"Erasing" not in vm.text() and used(disk) == empty,
              "another word than ERASE erases nothing")
        vm.key("esc", 0.3)
        vm.key("ret", 0.3)
        typed(vm, "erase")
        shot(vm, out, "4-confirm")
        # About 60 MB is written and read twice: slow enough to look at
        vm.cmd("block_set_io_throttle second 40000000 0 0 0 0 0", 0)
        start = time.time()
        vm.key("ret", 0)
        for name, line, after in CUTS:
            if not vm.wait(line, 60):
                break
            time.sleep(after)
            copy = os.path.join(disks, name + ".img")
            cut(vm, disk, copy)
            if name == "copied-half":
                shot(vm, out, "5-progress")
            copies.append((name, copy))
        done = vm.wait(b"STATE: Complete", 120)
        if not check(done, "it says that NeolyxOS is installed (%.0f s)" % (time.time() - start)):
            shot(vm, out, "failed")
            return None
        check(len(copies) == len(CUTS), "the disk was copied at %d moments" % len(copies))
        time.sleep(0.3)
        shot(vm, out, "6-done")
        try:
            vm.key("ret", 0.5)          # -no-reboot: the restart ends QEMU
            vm.p.wait(10)
        except (OSError, RuntimeError, subprocess.TimeoutExpired):
            pass
        check(b"[BOOT] Installed: restarting" in vm.text() and vm.p.poll() is not None, "Enter restarts the computer")
    finally:
        vm.kill()
    check(q.run("mtype", "-i", image, "::/Users/ana/secret.txt") == b"the personal text 4711\n", "the install disk is as it was")
    check_disk(tool, disk, disks)
    return copies


def does_not_start(name, copy, out):
    vm = machine(copy, os.path.join(out, "cut-%s.log" % name), out, ("-nic", "none"))
    try:
        end = time.time() + 20
        while time.time() < end and KERNEL not in vm.text() and b"No bootable" not in vm.text():
            time.sleep(0.2)
        time.sleep(1)
        text = vm.text()
        check(KERNEL not in text and b"No bootable" in text,
              "power lost while " + name + ": the firmware runs and finds nothing to start")
    finally:
        vm.kill()


# ---- The installed system ----

def page(vm, name):
    since = len(vm.text())
    vm.key("ret", 0.2)
    ok = wait_new(vm, b"[SETUP] page: " + name.encode(), 20, since)
    time.sleep(1)
    return ok


def open_notes(vm):
    since = len(vm.text())
    b.search(vm, "notes")
    return wait_new(vm, b"[NOTES] opened window", 30, since)


def setup(disk, out, tool):
    vm = machine(disk, os.path.join(out, "setup.log"), out, ("-nic", "none"))
    try:
        if not check(vm.wait(b"starting first-run setup", 60) and vm.wait(q.READY, 60),
                     "the new disk starts alone, with Setup"):
            shot(vm, out, "setup-failed")
            return
        check(b"[BOOTVOL] Mounted the system partition at / (nxfs)" in vm.text(), "it runs from its NXFS partition")
        time.sleep(2)
        ok = all(page(vm, p) for p in ("language", "region", "accessibility", "network", "account"))
        typed(vm, NAME)
        vm.key("tab")
        vm.key("tab")
        typed(vm, PASSWORD)
        vm.key("tab")
        typed(vm, PASSWORD)
        ok = ok and all(page(vm, p) for p in ("ketivee-id", "privacy", "appearance", "setting-up"))
        ok = ok and vm.wait(b"[SETUP] page: done", 60) and vm.wait(b"[SETUP] account created", 5)
        shot(vm, out, "setup-done")
        if not check(ok, "Setup makes an account"):
            return
        time.sleep(2)                       # the page is still moving in
        vm.key("ret", 0.2)
        check(vm.wait(b"[SETUP] assistant closed", 20), "and closes")
        time.sleep(3)
        if not check(open_notes(vm), "Notes opens"):
            return
        time.sleep(1)
        vm.key("ctrl-n", 1)
        typed(vm, NOTE)
        vm.key("ctrl-s", 0.5)
        check(vm.wait(b"[NOTES] saved", 20), "a note is saved")
        shot(vm, out, "note-saved")
        time.sleep(3)
    finally:
        vm.kill()
    rc, text = nxfs(tool, disk, "get", "/Users/Documents/Notes/%s.txt" % NOTE)
    check(rc == 0 and NOTE.encode() in text, "it is on the disk")


def restart(disk, out):
    vm = machine(disk, os.path.join(out, "restart.log"), out, ("-nic", "none"), port=3)
    try:
        if not check(vm.wait(b"[LOCK] sign-in shown", 60) and vm.wait(q.READY, 60), "on port 3 it starts and asks for the password"):
            shot(vm, out, "restart-failed")
            return
        time.sleep(2)
        typed(vm, PASSWORD)
        vm.key("ret")
        check(vm.wait(b"[LOCK] unlocked", 30), "the password is right")
        time.sleep(2)
        since = len(vm.text())
        check(open_notes(vm) and wait_new(vm, b"[NOTES] opened /Users", 20, since), "the note is there after the restart")
        time.sleep(1)
        shot(vm, out, "note-again")
    finally:
        vm.kill()


def both(image, disk, out):
    # As after the installation: the install disk on port 0, the new one on port 1
    # (a disk without partitions is only looked for on port 0)
    for first, other, port, name, want, never in (
            (disk, image, 1, "new", b"[BOOTVOL] Mounted the system partition at / (nxfs)", b"at / (no partitions)"),
            (image, disk, 0, "install", b"at / (no partitions)", b"Mounted the system partition")):
        vm = machine(first, os.path.join(out, "both-%s.log" % name), out, second(other, 1 - port, 2), port=port)
        try:
            check(vm.wait(q.READY, 60) and want in vm.text() and never not in vm.text(),
                  "both disks: started from the %s disk, it runs from the %s disk" % (name, name))
        finally:
            vm.kill()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-install"))
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    for tool in ("sgdisk", "fsck.fat", "mcopy", "mdir", "gcc", "make", "qemu-system-x86_64"):
        if not shutil.which(tool):
            q.stop("'%s' not found" % tool)
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    # Not below /tmp, which may be memory
    disks = tempfile.mkdtemp(prefix="disk-", dir=out)
    try:
        q.run("make", "-s", "-C", "tools/nxfs", cwd=q.ROOT)
        tool = os.path.join(q.ROOT, "tools/nxfs/build/nxfs")
        image = b.make_image(a.image, disks, "install-disk.img", False)
        disk = os.path.join(disks, "new.img")
        with open(disk, "wb") as f:
            f.truncate(DISK_SIZE)
        copies = install(image, disk, disks, out, tool)
        if copies is not None:
            for name, copy in copies:
                does_not_start(name, copy, out)
                os.remove(copy)
            setup(disk, out, tool)
            restart(disk, out)
            both(image, disk, out)
            if a.keep:
                os.replace(disk, os.path.join(out, "new.img"))
    except Exception as e:                  # a stopped machine fails the test
        check(False, "stopped: %r" % e)
    finally:
        shutil.rmtree(disks, ignore_errors=True)
    q.log("RESULT: " + ("FAIL" if bad else "PASS"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
