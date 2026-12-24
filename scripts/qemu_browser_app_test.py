#!/usr/bin/env python3
"""
NeolyxOS - the browser is an ordinary app (no browser code in the kernel).

Zepra is built in its own repository, so another program stands in for it:
/apps/cxxhello is copied to /apps/Zepra on a private image. It is started
from the app drawer; search for "browser" must then bring its window forward
and not start a second copy, although the window has another title. After it
is closed the desktop runs on and search starts it again. On an image
without /apps/Zepra, search says that it is not available yet. The boot menu
(F2) follows the keyboard, and the desktop starts from it as usual. (Its
browser entry is NeolyxOS Rescue: qemu_rescue_test.py.)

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

BOOT_LOG = "::/EFI/NEOLYX/boot.log"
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


def last_log():
    """A saved log of the last normal start, of the kernel's fixed size"""
    text = b"NeolyxOS kernel log (desktop started)\n" + b"".join(b"line %d of the last start\n" % i for i in range(1, 200))
    text += b"\x1b[32mlast normal start 4711\x1b[0m\n"
    return text + b" " * (65536 - len(text) - 1) + b"\n"


def make_image(source, work, name, standin):
    """standin: False, True for /apps/cxxhello, or another program's path"""
    image = os.path.join(work, name)
    shutil.copyfile(source, image)
    for d in ("::/System", "::/System/Config"):
        if not mtools_ok(image, d):
            q.run("mmd", "-i", image, d)
    q.run("mcopy", "-o", "-i", image, "-", MARKER, input=b"[setup]\n")
    # An installed system: only then does the kernel offer its boot menu
    q.run("mcopy", "-o", "-i", image, "-", "::/EFI/BOOT/instald.mrk", input=b"installed\n")
    q.run("mcopy", "-o", "-i", image, "-", BOOT_LOG, input=last_log())
    if standin:
        prog = os.path.join(work, "Zepra")
        q.run("mcopy", "-o", "-i", image, "::" + (standin if isinstance(standin, str) else "/apps/cxxhello"), prog)
        q.run("mcopy", "-o", "-i", image, prog, "::/apps/Zepra")
    return image


def drawer_start(vm, path):
    programs = [l.split()[3] for l in vm.text().decode("latin1").splitlines()
                if l.startswith("[DRAWER] Found program /apps/")]
    if path not in programs:
        return False
    # Several machines run at once: a key can get lost, so look and try again
    started = b"[DRAWER] Launching " + path.encode() + b"\n"
    for wait in (0.05, 0.1, 0.15):
        vm.key("meta_l", 2)
        vm.key("right")
        for _ in range(len(programs) + 2):
            vm.key("left", wait)
        for _ in range(programs.index(path)):
            vm.key("right", wait)
        vm.key("ret", 1)
        if started in vm.text().replace(b"\r", b""):
            return True
        vm.key("esc", 0.5)
    return False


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


def open_boot_menu(vm):
    # The kernel looks for F2 for about half a second after this line. (The
    # UEFI loader has an F2 menu of its own before that.)
    vm.wait(b"[BOOT] NeolyxOS detected", 60)
    end = time.time() + 3
    while time.time() < end and b"F2 pressed" not in vm.text():
        vm.key("f2", 0.02)
    ok = vm.wait(b"Boot Firmware displayed", 5)
    time.sleep(0.5)
    return ok


def pick(vm, entry, picture=None):
    """An icon of the boot menu: 0 NeolyxOS, 1 Rescue, 2 Zepra, 3 Options"""
    for _ in range(entry):
        vm.key("right", 0.2)
    if picture:
        vm.cmd("screendump " + picture, 0.3)
    vm.key("ret", 0.5)


def boot_menu(vm, out, check):
    if not check(open_boot_menu(vm), "F2 shows the boot menu"):
        return
    vm.cmd("screendump " + os.path.join(out, "menu.ppm"), 0.3)
    pick(vm, 3)
    for key in ("down", "down", "down", "ret"):    # Messages, Install, Firmware, Help
        vm.key(key, 0.2)
    check(b"[MENU] Options" in vm.text() and b"[MENU] Help" in vm.text(), "it follows every arrow key")
    vm.key("esc", 0.3)
    vm.key("esc", 0.3)
    vm.key("ret", 0.5)
    check(vm.wait(q.READY, 60), "NeolyxOS starts the desktop")
    search(vm, "browser")
    check(vm.wait(b"[DESKTOP] not available yet: Zepra", 5), "with a working keyboard")


def run_all(source, out, scenarios):
    """Runs every (name, function(vm, out, check), stand-in on the image) on a
    machine of its own, all at once: nothing here measures time or memory. With
    NEOLYX_VMS=1 in the environment, one after the other. A function's attribute "prepare"(image, work) may change the image first and
    return more QEMU arguments."""
    os.makedirs(out, exist_ok=True)
    bad = []

    def run(name, scenario, standin):
        def check(ok, what):
            q.log(("ok    " if ok else "FAIL  ") + name + ": " + what)
            if not ok:
                bad.append(what)
            return ok
        # Disks next to the results: /tmp may be memory with a quota, and a full
        # one looks like a broken drive.
        work = tempfile.mkdtemp(prefix="nx-browser-")
        disks = tempfile.mkdtemp(prefix="disk-", dir=out)
        vm = None
        try:
            image = make_image(source, disks, name + ".img", standin)
            prepare = getattr(scenario, "prepare", None)
            extra = prepare(image, work) if prepare else ()
            vm = q.Vm(image, os.path.join(out, name + ".log"), work, extra)
            vm.work = work
            scenario(vm, out, check)
            check(b"[SESSION]" not in vm.text() and b"KERNEL EXCEPTION" not in vm.text() and
                  b"('desktop') exited" not in vm.text(), "no browser session in the kernel, no crash")
        except BaseException as e:      # a stopped VM must fail the test, not hide in a thread
            check(False, "stopped: %r" % e)
        finally:
            if vm:
                vm.kill()
                if q.partitioned(vm.image):     # the system on NXFS: must be whole after it
                    said = q.subprocess.run(["fsck.fat", "-n", vm.image], stdout=q.subprocess.PIPE,
                                            stderr=q.subprocess.STDOUT).stdout.decode("latin1")
                    check("RESULT: CLEAN" in said or "RESULT: LOST SPACE" in said, "the NXFS volume is whole")
                    if "RESULT: CLEAN" not in said:
                        q.log(name + ": " + said.strip().replace("\n", " | "))
            shutil.rmtree(work, ignore_errors=True)
            shutil.rmtree(disks, ignore_errors=True)

    jobs = [threading.Thread(target=run, args=j) for j in scenarios]
    alone = os.environ.get("NEOLYX_VMS") == "1"
    for j in jobs:
        j.start()
        if alone:
            j.join()
    for j in jobs:
        j.join()
    q.log("RESULT: " + ("FAIL" if bad else "PASS"))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-browser-app"))
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    if not mtools_ok(a.image, "::/apps/cxxhello"):
        q.stop("/apps/cxxhello is not on the image (it needs g++ 15)")
    return run_all(a.image, os.path.abspath(a.out), (
        ("with", with_browser, True), ("without", without_browser, False), ("menu", boot_menu, False)))


if __name__ == "__main__":
    sys.exit(main())
