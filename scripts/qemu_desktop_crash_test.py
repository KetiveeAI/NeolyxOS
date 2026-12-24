#!/usr/bin/env python3
"""NeolyxOS - what happens when the desktop crashes.

Ends the desktop on purpose, in several ways, and checks what the kernel does
(docs/kernel/proposals/desktop-crash-recovery.md, step 3):

  notes    a crash with unsaved text in Notes: the old picture is gone, the
           text of the note is on the disk, an "r" typed at that moment does
           not restart the computer, other keys do nothing, R does restart it
  virtio   the same screen on a virtio-gpu display
  busy     a crash while a program runs that does not exit by itself: "Apps
           are closing" is on the screen, and after 3 seconds it is ended
  exit     the desktop exits by itself

Needs an image with a desktop that has the crash keys:

  EXTRA_CFLAGS=-DDESKTOP_CRASH_TEST DESKTOP_CRASH_TEST=1 ./build_all.sh clean
  DESKTOP_CRASH_TEST=1 ./rebuild_image.sh

Build it in a copy of the tree, so the test desktop does not end up in yours.

Usage: scripts/qemu_desktop_crash_test.py [--image FILE] [--out DIR] [--only NAME]
Exit status: 0 when every check passed, 1 otherwise.
Needs: qemu-system-x86_64 with KVM, OVMF, mtools. Never changes the image.
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
import qemu_browser_app_test as b       # noqa: E402
import qemu_install_powercut_test as q  # noqa: E402

VIRTIO = ("-vga", "none", "-device", "virtio-vga")
NOTE = "crash test note"


def wait_for_other_vms():
    """One VM at a time on this machine: up to 15 minutes"""
    end = time.time() + 900
    while subprocess.run(["pgrep", "-x", "qemu-system-x86"], stdout=subprocess.DEVNULL).returncode == 0:
        if time.time() > end:
            raise RuntimeError("another QEMU is still running")
        time.sleep(0.3)


def picture(vm, path):
    """Screenshot: (width, height, RGB bytes)"""
    if os.path.exists(path):
        os.unlink(path)
    vm.cmd("screendump " + path, 0)
    end = time.time() + 5
    while time.time() < end:
        if os.path.exists(path):
            data = open(path, "rb").read()
            head = data.split(b"\n", 3)
            if len(head) == 4 and head[0] == b"P6":
                w, h = map(int, head[1].split())
                if len(head[3]) == w * h * 3:
                    return w, h, head[3]
        time.sleep(0.05)
    raise RuntimeError("no screenshot " + path)


def is_text_screen(pic):
    """One row of text at the top, with its own background; the rest black"""
    w, h, data = pic
    top, rest = data[:w * 3 * 32], data[w * 3 * 32:]
    return any(top) and not any(rest)


def wait_text_screen(vm, path, seconds):
    end = time.time() + seconds
    while time.time() < end:
        if is_text_screen(picture(vm, path)):
            return True
        time.sleep(0.05)
    return False


def gone(vm, seconds):
    """QEMU runs with -no-reboot: it ends when the computer restarts"""
    try:
        vm.p.wait(seconds)
        return True
    except subprocess.TimeoutExpired:
        return False


def r_restarts(vm, check):
    log = vm.text()
    vm.key("r", 0)
    check(gone(vm, 15), "R restarts the computer")
    new = vm.text()[len(log):]
    check(b"[VFS] All volumes synced" in new and b"[DESKTOPD] restarting" in new, "files saved before the restart")


def notes(vm, out, check):
    b.search(vm, "notes")
    check(vm.wait(b"[PROC] Spawned 'Notes'", 15), "Notes opens")
    time.sleep(2)
    for c in NOTE:
        vm.key("spc" if c == " " else c, 0.05)
    before = picture(vm, os.path.join(out, "notes-before.ppm"))
    check(not is_text_screen(before), "the desktop is on the screen")
    vm.key("f9", 0)
    vm.key("r", 0)                      # still typing
    check(wait_text_screen(vm, os.path.join(out, "notes-after.ppm"), 3), "the old picture is gone")
    vm.key("r", 0.2)
    check(vm.wait(b"[DESKTOPD] waiting for R", 10), "the text screen waits for a key")
    log = vm.text()
    check(b"('desktop') exited with code 142" in log, "the desktop ended with a page fault")
    check(b"[NOTES] saved before closing" in log, "Notes saved its text")
    check(b"[DESKTOPD] apps ended after the wait: 0" in log, "Notes exited by itself")
    check(b"keys ignored: 0" not in log and b"R pressed" not in log, "keys typed during the crash are ignored")
    for k in ("a", "ret", "spc", "esc", "ctrl-alt-delete"):
        vm.key(k, 0.1)
    vm.cmd("mouse_move 50 50", 1)
    check(vm.p.poll() is None and b"R pressed" not in vm.text(), "other keys and the mouse do nothing")
    check(is_text_screen(picture(vm, os.path.join(out, "notes-stop.ppm"))), "the text stays")
    r_restarts(vm, check)
    listing = subprocess.run(["mdir", "-b", "-/", "-i", vm.image, "::/Users/Documents/Notes"],
                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout.decode("latin1")
    names = [n.strip() for n in listing.splitlines() if NOTE in n]
    text = subprocess.run(["mtype", "-i", vm.image, names[0]], stdout=subprocess.PIPE).stdout if names else b""
    check(NOTE.encode() in text, "the note is on the disk")


def virtio(vm, out, check):
    check(b"[VIRTIO-GPU]" in vm.text(), "the virtio display is there")
    vm.key("f9", 0)
    check(vm.wait(b"[DESKTOPD] waiting for R", 10), "the text screen waits for a key")
    check(is_text_screen(picture(vm, os.path.join(out, "virtio-stop.ppm"))), "the text is on the virtio display")
    r_restarts(vm, check)


def busy(vm, out, check):
    check(b.drawer_start(vm, "/apps/ticker") and vm.wait(b"[PROC] Spawned 'ticker'", 15), "ticker runs")
    time.sleep(1)
    vm.key("f9", 0)
    check(wait_text_screen(vm, os.path.join(out, "busy-closing.ppm"), 2), "'Apps are closing' is shown")
    check(b"apps ended after the wait" not in vm.text(), "it is shown while apps still run")
    check(vm.wait(b"[DESKTOPD] waiting for R", 10), "the text screen waits for a key")
    log = vm.text()
    check(b"[DESKTOPD] apps ended after the wait: 0" not in log, "a program that stayed was ended")
    check(b"could not be ended" not in log, "none is left")
    a = picture(vm, os.path.join(out, "busy-stop.ppm"))
    old = os.path.join(out, "busy-closing.ppm")
    check(is_text_screen(a) and open(old, "rb").read()[-len(a[2]):] != a[2], "then the text about R is shown")
    size = len(vm.text())
    time.sleep(3)
    check(len(vm.text()) == size, "nothing runs any more")
    r_restarts(vm, check)


def leaves(vm, out, check):
    vm.key("f11", 0)
    check(vm.wait(b"('desktop') exited with code 3", 10), "the desktop exits")
    check(vm.wait(b"[DESKTOPD] waiting for R", 10), "the text screen waits for a key")
    check(is_text_screen(picture(vm, os.path.join(out, "exit-stop.ppm"))), "the text is shown")
    r_restarts(vm, check)


TESTS = (("notes", notes, ()), ("virtio", virtio, VIRTIO), ("busy", busy, ()), ("exit", leaves, ()))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-desktop-crash"))
    ap.add_argument("--only", choices=[t[0] for t in TESTS])
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    desktop = subprocess.run(["mtype", "-i", a.image, "::/EFI/BOOT/desktop.elf"], stdout=subprocess.PIPE).stdout
    if b"[CRASHTEST]" not in desktop:
        q.stop("the desktop on this image has no crash keys (see --help)")
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)

    failed = 0
    for name, test, extra in TESTS:
        if a.only and a.only != name:
            continue

        def check(ok, what):
            nonlocal failed
            failed += not ok
            print("[CRASH-TEST] %s %s: %s" % ("PASS" if ok else "FAIL", name, what), flush=True)

        work = tempfile.mkdtemp(prefix="crash-", dir=out)
        vm = None
        try:
            image = os.path.join(work, "disk.img")
            shutil.copy(a.image, image)
            subprocess.run(["mmd", "-i", image, "::/System/Config"], stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)   # may exist
            q.run("mcopy", "-o", "-i", image, "-", "::/System/Config/setup_complete.nlc", input=b"[setup]\n")
            wait_for_other_vms()
            vm = q.Vm(image, os.path.join(out, name + ".log"), work, extra)
            check(vm.wait(q.READY, 60), "the desktop is up")
            check(vm.wait(b"[DESKTOPD] watching the desktop", 1), "it is watched")
            time.sleep(1.5)
            test(vm, out, check)
            check(b"KERNEL EXCEPTION" not in vm.text() and b"KERNEL PANIC" not in vm.text(), "the kernel is fine")
        except Exception as e:          # report it and go on with the next one
            check(False, "stopped: %r" % e)
        finally:
            if vm:
                vm.kill()
            shutil.rmtree(work, ignore_errors=True)
    print("[CRASH-TEST] RESULT: %s" % ("FAIL (%d)" % failed if failed else "PASS"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
