#!/usr/bin/env python3
"""
NeolyxOS - the browser is an ordinary app (no browser code in the kernel).

Zepra is built in its own repository, so another program stands in for it:
/apps/cxxhello is copied to /apps/Zepra on a private image. It is started
from the app drawer; search for "browser" must then bring its window forward
and not start a second copy, although the window has another title. After it
is closed the desktop runs on and search starts it again. On an image
without /apps/Zepra, search says that it is not available yet. The browser
entry of the boot menu (F2) runs nothing and returns to the menu, from which
the desktop starts as usual.

Usage: scripts/qemu_browser_app_test.py [--image FILE] [--out DIR]
  --image FILE  image from build_all.sh and rebuild_image.sh (never written)
  --out DIR     serial logs, screens (default: build/qemu-browser-app)
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
Needs KVM and the same programs as qemu_install_powercut_test.py, whose VM
code it uses.

Copyright (c) 2025-2026 KetiveeAI
"""

import argparse
import os
import shutil
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_install_powercut_test as q  # noqa: E402

MARKER = "::/System/Config/setup_complete.nlc"
SPAWN = b"[PROC] Spawned 'Zepra'"
KEY = b"[CXXHELLO] key "
CLOSE_BUTTON = (861, 212)       # cxxhello's, on a 1280x800 screen


def mtools_ok(image, path):
    try:
        q.run("mdir", "-i", image, path)
        return True
    except Exception:
        return False


def make_image(source, work, name, standin):
    image = os.path.join(work, name)
    shutil.copyfile(source, image)
    for d in ("::/System", "::/System/Config"):
        if not mtools_ok(image, d):
            q.run("mmd", "-i", image, d)
    q.run("mcopy", "-o", "-i", image, "-", MARKER, input=b"[setup]\n")
    # An installed system: only then does the kernel offer its boot menu
    q.run("mcopy", "-o", "-i", image, "-", "::/EFI/BOOT/instald.mrk", input=b"installed\n")
    if standin:
        prog = os.path.join(work, "Zepra")
        q.run("mcopy", "-o", "-i", image, "::/apps/cxxhello", prog)
        q.run("mcopy", "-o", "-i", image, prog, "::/apps/Zepra")
    return image


def drawer_start(vm, path):
    programs = [l.split()[3] for l in vm.text().decode("latin1").splitlines()
                if l.startswith("[DRAWER] Found program /apps/")]
    if path not in programs:
        return False
    vm.key("meta_l", 2)
    vm.key("right")
    for _ in range(len(programs) + 2):
        vm.key("left", 0.05)
    for _ in range(programs.index(path)):
        vm.key("right", 0.05)
    vm.key("ret", 1)
    return True


def search(vm, word):
    vm.cmd("sendkey meta_l-spc", 0.7)
    for c in word:
        vm.key(c, 0.08)
    vm.key("down", 0.3)
    vm.key("ret", 0.5)


def with_browser(vm, out, check):
    if not check(vm.wait(q.READY, 60), "the desktop starts"):
        return
    if not check(drawer_start(vm, "/apps/Zepra") and vm.wait(b"[CXXHELLO] first frame on screen", 30),
                 "the app drawer starts /apps/Zepra"):
        return
    # Another window on top: search has to bring the browser back in front
    search(vm, "calculator")
    check(vm.wait(b"[PROC] Spawned 'Calculator'", 10), "another app opens over it")
    time.sleep(2)
    keys = vm.text().count(KEY)
    vm.key("h", 0.5)
    check(vm.text().count(KEY) == keys, "that app has the keyboard")
    time.sleep(2)       # past the 3 s in which a second start is refused anyway
    search(vm, "browser")
    time.sleep(1)
    vm.cmd("screendump " + os.path.join(out, "open.ppm"), 0.3)
    vm.key("h", 0.5)
    check(vm.text().count(KEY) == keys + 1, "search brings the browser window forward")
    check(vm.text().count(SPAWN) == 1, "and starts no second copy")
    vm.click(*CLOSE_BUTTON)
    if check(vm.wait(b"('Zepra') exited with code 0", 10), "closing the window ends the program"):
        time.sleep(1)
        search(vm, "browser")
        end = time.time() + 5
        while time.time() < end and vm.text().count(SPAWN) < 2:
            time.sleep(0.1)
        check(vm.text().count(SPAWN) == 2, "the desktop runs on and search starts it again")


def without_browser(vm, out, check):
    check(vm.wait(q.READY, 60), "the desktop starts without a browser on the image")
    search(vm, "browser")
    vm.cmd("screendump " + os.path.join(out, "missing.ppm"), 0.3)
    check(vm.wait(b"[DESKTOP] not available yet: Zepra", 5) and SPAWN not in vm.text(),
          "search says it is not available yet")


def boot_menu(vm, out, check):
    # The kernel looks for F2 for about half a second after this line. (The
    # UEFI loader has an F2 menu of its own before that.)
    vm.wait(b"[BOOT] NeolyxOS detected", 60)
    end = time.time() + 3
    while time.time() < end and b"F2 pressed" not in vm.text():
        vm.key("f2", 0.02)
    if not check(vm.wait(b"Boot Firmware displayed", 5), "F2 shows the boot menu"):
        return
    time.sleep(0.5)
    vm.cmd("screendump " + os.path.join(out, "menu.ppm"), 0.3)
    vm.key("right", 0.4)
    for _ in range(5):
        vm.key("down", 0.3)
    vm.key("ret", 1)
    vm.cmd("screendump " + os.path.join(out, "menu-browser.ppm"), 0.3)
    check(b"[BOOT] Zepra Browser: an app, opened from the desktop" in vm.text(), "its browser entry runs nothing")
    vm.key("spc", 0.5)      # leaves the message
    vm.key("left", 0.3)
    vm.key("ret", 0.5)
    check(vm.wait(q.READY, 60), "Boot NeolyxOS starts the desktop")
    search(vm, "browser")
    check(vm.wait(b"[DESKTOP] not available yet: Zepra", 5), "with a working keyboard")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-browser-app"))
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    if not mtools_ok(a.image, "::/apps/cxxhello"):
        q.stop("/apps/cxxhello is not on the image (it needs g++ 15)")
    os.makedirs(a.out, exist_ok=True)
    out, bad = os.path.abspath(a.out), []

    def run(name, scenario, standin):
        def check(ok, what):
            q.log(("ok    " if ok else "FAIL  ") + name + ": " + what)
            if not ok:
                bad.append(what)
            return ok
        work = tempfile.mkdtemp(prefix="nx-browser-")
        vm = None
        try:
            vm = q.Vm(make_image(a.image, work, name + ".img", standin), os.path.join(out, name + ".log"), work)
            scenario(vm, out, check)
            check(b"[SESSION]" not in vm.text() and b"KERNEL EXCEPTION" not in vm.text(),
                  "no browser session in the kernel, no crash")
        except BaseException as e:      # a stopped VM must fail the test, not hide in a thread
            check(False, "stopped: %r" % e)
        finally:
            if vm:
                vm.kill()
            shutil.rmtree(work, ignore_errors=True)

    # Three machines at once: nothing here measures time or memory
    jobs = [threading.Thread(target=run, args=j) for j in (
        ("with", with_browser, True), ("without", without_browser, False), ("menu", boot_menu, False))]
    for j in jobs:
        j.start()
    for j in jobs:
        j.join()
    q.log("RESULT: " + ("FAIL" if bad else "PASS"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
