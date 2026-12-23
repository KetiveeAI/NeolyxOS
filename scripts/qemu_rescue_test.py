#!/usr/bin/env python3
"""
NeolyxOS Rescue, from the boot menu to the browser and back (docs/RECOVERY.md).

Zepra is built in its own repository, so /apps/cxxhello stands in for it.
Every machine is an installed system; F2 opens the boot menu and everything
is chosen with the keyboard there. At once, on a machine each:
  shell    "NeolyxOS Rescue": no dock, drawer or shortcuts; the saved log of
           the last normal start is shown and not overwritten; the browser
           starts with --recovery, once, by keyboard and by pointer; closing
           it returns to Rescue; Shut Down turns the machine off
  browser  "Zepra Browser - Get Help Online": it opens by itself, and does
           not come back by itself after it was closed
  missing  the same without /apps/Zepra: Rescue says so
  offline  the same without a network: nothing starts until the cable is in

Usage: scripts/qemu_rescue_test.py [--image FILE] [--out DIR]
  --image FILE  image from build_all.sh and rebuild_image.sh (never written)
  --out DIR     serial logs, screens (default: build/qemu-rescue)
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
Needs KVM and the same programs as qemu_browser_app_test.py.

Copyright (c) 2025-2026 KetiveeAI
"""

import argparse
import os
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_install_powercut_test as q  # noqa: E402
import qemu_browser_app_test as b  # noqa: E402

RESCUE, BROWSER = 3, 4              # entries of the boot menu's right-hand list
WINDOW = b"[CXXHELLO] first frame on screen"
ENDED = b"[RESCUE] the browser ended"
UP = b"[RESCUE] network connection is up"
ITEM_X, ITEM_Y = 640, 281       # Rescue's first item on a 1280x800 screen


def shot(vm, out, name):
    vm.cmd("screendump " + os.path.join(out, name + ".ppm"), 0.3)


def count_is(vm, what, n, seconds=5):
    end = time.time() + seconds
    while time.time() < end and vm.text().count(what) < n:
        time.sleep(0.1)
    return vm.text().count(what) == n


def enter(vm, entry, check, out, name):
    if not check(b.open_boot_menu(vm), "F2 shows the boot menu"):
        return False
    b.pick_right(vm, entry, os.path.join(out, name + "-menu.ppm"))
    return check(vm.wait(b"[RESCUE] NeolyxOS Rescue", 30) and vm.wait(q.READY, 60), "the entry starts Rescue")


def close_browser(vm, check, n=1):
    vm.click(*b.CLOSE_BUTTON)
    return check(count_is(vm, ENDED, n, 10), "closing the browser returns to Rescue")


def shell(vm, out, check):
    if not enter(vm, RESCUE, check, out, "shell"):
        return
    check(vm.wait(UP, 30), "it sees the network")
    check(b"[LOCK]" not in vm.text(), "no sign-in")
    time.sleep(1.5)
    check(b.SPAWN not in vm.text(), "the browser does not start by itself")
    shot(vm, out, "rescue")

    vm.key("meta_l", 1)                                     # the app drawer
    vm.cmd("sendkey ctrl-shift-esc", 1)                     # Task Manager
    check(b"[PROC] Spawned" not in vm.text().split(q.READY)[1], "no drawer, no shortcuts")

    vm.key("down", 0.3)
    vm.key("ret", 0.7)
    shot(vm, out, "log")
    check(b"[RESCUE] showing the saved log" in vm.text(), "the log page opens")
    vm.key("esc", 0.3)
    vm.key("up", 0.3)
    vm.key("ret", 0.5)
    if not check(vm.wait(WINDOW, 20), "Enter starts the browser"):
        return
    check(b"[CXXHELLO] argument 1: --recovery" in vm.text(), "with --recovery")
    keys = vm.text().count(b.KEY)
    vm.key("h", 0.5)
    check(vm.text().count(b.KEY) == keys + 1, "its window has the keyboard")
    shot(vm, out, "browser-open")
    close_browser(vm, check)
    vm.click(ITEM_X, ITEM_Y)
    check(count_is(vm, b.SPAWN, 2) and count_is(vm, WINDOW, 2, 20), "a click starts it again")
    close_browser(vm, check, 2)

    for _ in range(3):                  # Shut Down; Erase and Start Over comes after it
        vm.key("down", 0.15)
    vm.key("ret", 1)
    shot(vm, out, "shutdown")
    log = q.run("mtype", "-i", vm.image, b.BOOT_LOG)
    check(log.replace(b"\r", b"") == b.last_log(), "the saved log is not overwritten")
    vm.key("ret", 0)
    end = time.time() + 15
    while time.time() < end and vm.p.poll() is None:
        time.sleep(0.1)
    check(vm.p.poll() is not None, "Shut Down turns the computer off")


def browser(vm, out, check):
    if not enter(vm, BROWSER, check, out, "browser"):
        return
    if not check(vm.wait(WINDOW, 40), "the browser opens by itself"):
        return
    check(b"[CXXHELLO] argument 1: --recovery" in vm.text(), "with --recovery")
    time.sleep(0.5)
    shot(vm, out, "browser-auto")
    close_browser(vm, check)
    time.sleep(3)
    check(vm.text().count(b.SPAWN) == 1, "it stays closed")
    shot(vm, out, "after-browser")


def missing(vm, out, check):
    if not enter(vm, BROWSER, check, out, "missing"):
        return
    vm.wait(UP, 30)
    vm.key("ret", 0.5)
    shot(vm, out, "missing")
    check(b"[RESCUE] browser refused: not on this system" in vm.text(), "Rescue says it is not on this system")


def offline(vm, out, check):
    nic = [l.split(":")[0].strip() for l in vm.cmd("info network").splitlines() if "nic" in l or "e1000" in l]
    nic = [n.lstrip("\\ ") for n in nic if n]
    if not check(bool(nic), "the machine has a network card"):
        return
    vm.cmd("set_link %s off" % nic[-1])
    if not enter(vm, BROWSER, check, out, "offline"):
        return
    time.sleep(1)
    vm.key("ret", 0.5)
    shot(vm, out, "waiting")
    check(b"[RESCUE] browser refused: no network connection" in vm.text(), "Rescue says there is no connection")
    check(vm.wait(b"[RESCUE] stopped waiting for the network", 25), "it stops waiting")
    shot(vm, out, "offline")
    check(b.SPAWN not in vm.text(), "nothing was started")
    vm.cmd("set_link %s on" % nic[-1])
    if check(vm.wait(UP, 40), "the cable is noticed when it is plugged in"):
        vm.key("ret", 0.5)
        check(vm.wait(WINDOW, 20), "and the browser can be started")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-rescue"))
    ap.add_argument("--only", default="", help="names of scenarios, separated by commas")
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    if not b.mtools_ok(a.image, "::/apps/cxxhello"):
        q.stop("/apps/cxxhello is not on the image (it needs g++ 15)")
    jobs = [("shell", shell, True), ("browser", browser, True), ("missing", missing, False), ("offline", offline, True)]
    if a.only:
        jobs = [j for j in jobs if j[0] in a.only.split(",")]
    return b.run_all(a.image, os.path.abspath(a.out), jobs)


if __name__ == "__main__":
    sys.exit(main())
