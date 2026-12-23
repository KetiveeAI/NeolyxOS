#!/usr/bin/env python3
"""
NeolyxOS - nothing behind the boot menu without the password
(docs/kernel/proposals/boot-menu-password.md, step 1).

The F2 boot menu asks for no password, so nothing in it may show or change
personal files. At once, on a machine each:
  menu     every entry is visited: no Terminal, no disk tool
  mouse    the pointer alone goes through the menu and into Rescue
  messages the switch under Options shows the start-up messages
  restart, off
           the two buttons at the bottom
  rescue   a program running in NeolyxOS Rescue in the browser's place can not
           list, read or change anything under /Users; the files stay as they were
  normal   the same program can, after a normal start
  install  nothing in the menu installs or changes another disk

With --installer, only the installer itself, for work on it, on an image whose
kernel was built with KCFLAGS=-DINSTALLER_WRITES_TARGET=1: it follows the
keyboard, erases a second disk only after ERASE was typed, never the disk the
system runs from, and leaves none of its old files. The test fails until the
new disk really holds the system (kernel/include/core/installer.h).

Usage: scripts/qemu_boot_menu_test.py [--image FILE] [--out DIR] [--only NAMES] [--installer]
  --image FILE  image from build_all.sh and rebuild_image.sh (never written)
  --out DIR     serial logs, screens (default: build/qemu-boot-menu)
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
Needs KVM, mkfs.fat and the same programs as qemu_browser_app_test.py.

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

RESCUE = 1                          # icon of the menu
FILES = {"secret.txt": b"the personal text 4711\n", "other.txt": b"other\n", "gone.txt": b"gone\n"}
NOTES = "::/Users/ana/notes"
DISK_GB = 17
ESP = 2048 * 512                    # where the installer puts the first partition


def shot(vm, out, name):
    vm.cmd("screendump " + os.path.join(out, name + ".ppm"), 0.3)


def personal_files(image, work):
    for d in ("::/Users", "::/Users/ana", NOTES, "::/System/Security", "::/tmp"):
        if not b.mtools_ok(image, d):
            q.run("mmd", "-i", image, d)
    for name, text in FILES.items():
        q.run("mcopy", "-o", "-i", image, "-", NOTES + "/" + name, input=text)
    q.run("mcopy", "-o", "-i", image, "-", "::/System/Security/probe.txt", input=b"next to the account store\n")
    return ()


def names(image, folder):
    return sorted(n for n in q.run("mdir", "-b", "-i", image, folder).decode().split("\n") if n)


def answers(vm):
    return dict(l[len("[PERSONAL] "):].strip().split(": ") for l in vm.text().decode("latin1").splitlines()
                if l.startswith("[PERSONAL] ") and ": " in l)


def said(vm):
    return [l[7:].strip() for l in vm.text().decode("latin1").splitlines() if l.startswith("[MENU] ")]


ICONS = [(352, 330), (544, 330), (736, 330), (928, 330)]    # on a 1280x800 screen
BUTTON_Y = 465                                              # the chosen icon's button
RESTART, SHUT_DOWN, BACK = (580, 710), (700, 710), (640, 721)


def menu(vm, out, check):
    """Every entry, except those that restart the machine"""
    if not check(b.open_boot_menu(vm), "F2 shows the boot menu"):
        return
    shot(vm, out, "menu")
    b.pick(vm, 3)
    shot(vm, out, "options")
    for _ in range(12):
        vm.key("up", 0.05)
    vm.key("ret", 0.2)
    vm.key("ret", 0.2)                      # the switch, on and off
    for _ in range(3):
        vm.key("down", 0.1)
        vm.key("ret", 0.3)
        vm.key("esc", 0.3)
    for _ in range(9):
        vm.key("down", 0.05)
    vm.key("ret", 0.3)
    switch = "Show messages while starting"
    check(said(vm) == ["Options", switch, switch, "Back", "Help", "Back", "About", "Back", "Back"],
          "Options holds the switch, firmware settings, Help and About: no Terminal, no disk tool")
    check(b"Launching Terminal Shell" not in vm.text(), "no terminal was started")


def mouse(vm, out, check):
    """The pointer alone, from the menu to Rescue"""
    if not check(b.open_boot_menu(vm), "F2 shows the boot menu"):
        return
    vm.click(*ICONS[3])
    check(not said(vm), "the first click only chooses")
    shot(vm, out, "mouse")
    vm.click(ICONS[3][0], BUTTON_Y)
    check(said(vm) == ["Options"], "the button under the icon opens it")
    vm.click(*BACK)
    vm.click(20, 20)
    check(said(vm) == ["Options", "Back"], "Back works, a click beside everything does nothing")
    vm.click(*ICONS[1])
    vm.click(*ICONS[1])
    check(said(vm)[-1] == "NeolyxOS Rescue" and vm.wait(b"[RESCUE] NeolyxOS Rescue", 30) and vm.wait(q.READY, 60),
          "a second click on an icon starts it")
    time.sleep(0.5)
    vm.click(640, 349)
    check(vm.wait(b"[RESCUE] ", 5), "the mouse still works in Rescue")
    shot(vm, out, "mouse-rescue")


def ends(where, name):
    def scenario(vm, out, check):
        if not check(b.open_boot_menu(vm), "F2 shows the boot menu"):
            return
        try:
            vm.click(*where)
        except OSError:                     # QEMU ended before the button was let go
            pass
        end = time.time() + 15
        while time.time() < end and vm.p.poll() is None:
            time.sleep(0.1)
        check(said(vm) == [name] and vm.p.poll() is not None, name + " works with one click")
        check((b"[POWER] Restarting" in vm.text()) == (name == "Restart"), "and is not the other one")
    return scenario


def messages(vm, out, check):
    """The switch shows the log on the screen"""
    if not check(b.open_boot_menu(vm), "F2 shows the boot menu"):
        return
    b.pick(vm, 3)
    vm.key("ret", 0.2)
    vm.key("esc", 0.3)
    vm.key("ret", 1)
    shot(vm, out, "messages")
    check(b"Verbose boot, from the menu" in vm.text() and vm.wait(q.READY, 60), "NeolyxOS starts with its messages shown")


def rescue(vm, out, check):
    if not check(b.open_boot_menu(vm), "F2 shows the boot menu"):
        return
    b.pick(vm, RESCUE)
    if not check(vm.wait(b"[RESCUE] network connection is up", 60) and vm.wait(q.READY, 30), "Rescue starts"):
        return
    check(b"personal files are hidden from programs" in vm.text(), "protection is on")
    time.sleep(0.5)
    vm.key("ret", 0.3)
    if not check(vm.wait(b"[PERSONAL] done", 15), "a program runs in the browser's place"):
        return
    a = answers(vm)
    q.log("rescue: " + str(a))
    check(a.pop("use the temporary folder", "") == "yes", "it can use the temporary folder")
    check(len(a) == 9 and set(a.values()) == {"no"}, "it gets at no personal file and not at the account store's folder")
    vm.kill()
    check(names(vm.image, NOTES) == sorted(NOTES + "/" + n for n in FILES), "nothing was added, moved or deleted")
    check(q.run("mtype", "-i", vm.image, NOTES + "/secret.txt") == FILES["secret.txt"], "the file is as it was")


def normal(vm, out, check):
    if not check(vm.wait(q.READY, 60), "the desktop starts"):
        return
    check(b.drawer_start(vm, "/apps/personaltest") and vm.wait(b"[PERSONAL] done", 15), "the same program runs")
    a = answers(vm)
    q.log("normal: " + str(a))
    check(a.pop("read beside the account store", "") == "no", "it does not get at the account store's folder")
    check(len(a) == 9 and set(a.values()) == {"yes"}, "personal files are there for programs as usual")


def second_disk(image, work):
    """An older installation: the same layout, with personal files in it"""
    disk = os.path.join(work, "second.img")
    with open(disk, "wb") as f:
        f.truncate(DISK_GB << 30)
    q.run("mkfs.fat", "-F", "32", "-s", "8", "-R", "32", "-f", "2", "--offset", "2048", disk, "204800")
    part = "%s@@%d" % (disk, ESP)
    for d in ("::/Users", "::/Users/ana", NOTES):
        q.run("mmd", "-i", part, d)
    for n in range(40):             # enough to reach the later parts of the file table
        q.run("mcopy", "-i", part, "-", "%s/note%02d.txt" % (NOTES, n), input=b"old personal text\n" * 2000)
    return ("-drive", "file=%s,format=raw,if=none,id=second" % disk, "-device", "ide-hd,drive=second,bus=ahci0.1")


def installer(vm, out, check):
    disk = os.path.join(vm.work, "second.img")
    part = "%s@@%d" % (disk, ESP)
    old = names(part, NOTES)
    if not check(len(old) == 40 and b.open_boot_menu(vm), "a second disk with files, and the boot menu"):
        return
    b.pick(vm, 3)
    vm.key("down", 0.2)
    vm.key("ret", 0.5)
    check(vm.wait(b"STATE: Welcome", 10), "Install starts the installer")
    vm.key("esc", 0.5)
    check(b"[BOOT] Installer cancelled" in vm.text(), "Esc leaves it again")
    vm.key("ret", 0.5)
    for state in (b"User Intent", b"Disk selection"):
        vm.key("ret", 0.4)
        if not check(vm.wait(b"STATE: " + state, 5), "it follows the keyboard: " + state.decode()):
            return
    shot(vm, out, "disks")
    for state in (b"Layout", b"Summary", b"Typed confirmation"):
        vm.key("ret", 0.4)
        if not check(vm.wait(b"STATE: " + state, 5), "it follows the keyboard: " + state.decode()):
            return
    shot(vm, out, "confirm")
    for _ in range(3):
        vm.key("ret", 0.2)
    for c in "yes":
        vm.key(c, 0.1)
    vm.key("ret", 0.5)
    check(b"Creating GPT" not in vm.text() and names(part, NOTES) == old, "Enter or another word erases nothing")
    vm.key("esc", 0.3)
    vm.key("ret", 0.3)
    for c in "erase":
        vm.key(c, 0.1)
    shot(vm, out, "typed")
    vm.key("ret", 0.5)
    if not check(vm.wait(b"All partitions formatted", 30), "ERASE and Enter erase the chosen disk"):
        return
    left = names(part, "::/")
    check(not any("Users" in n for n in left), "none of its old files is left")
    check(vm.wait(b"Installation screen complete", 60), "the installer goes on")
    shot(vm, out, "installed")
    there = names(part, "::/")
    q.log("installer: on the new disk: " + (", ".join(there) or "nothing"))
    check(any("EFI" in n.upper() for n in there), "the new disk holds the system")
    vm.key("ret", 1.5)
    try:                            # -no-reboot: the restart ends QEMU
        for _ in range(12):
            if vm.p.poll() is not None:
                break
            vm.key("ret", 1)
    except (OSError, RuntimeError):
        pass
    check(vm.wait(b"[BOOT] Installed: restarting", 1) or b"[BOOT] Installed: restarting" in vm.text(),
          "the computer restarts afterwards")


def install(vm, out, check):
    disk = os.path.join(vm.work, "second.img")
    part = "%s@@%d" % (disk, ESP)
    old = names(part, NOTES)
    if not check(len(old) == 40 and b.open_boot_menu(vm), "a second disk with files, and the boot menu"):
        return
    written = os.stat(disk).st_mtime_ns
    b.pick(vm, 3)
    shot(vm, out, "install")
    for _ in range(4):                      # to Back, the last one
        vm.key("down", 0.1)
        vm.key("ret", 0.2)
        vm.key("esc", 0.2)
    check("Install NeolyxOS" not in said(vm), "the menu does not offer to install, which does not work yet")
    check(b"[INSTALL]" not in vm.text() and names(part, NOTES) == old and os.stat(disk).st_mtime_ns == written,
          "no disk was changed")


rescue.prepare = normal.prepare = personal_files
install.prepare = installer.prepare = second_disk


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-boot-menu"))
    ap.add_argument("--only", default="", help="names of scenarios, separated by commas")
    ap.add_argument("--installer", action="store_true", help="test the installer itself (developer kernel)")
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    if not b.mtools_ok(a.image, "::/apps/personaltest"):
        q.stop("/apps/personaltest is not on the image")
    jobs = [("menu", menu, False), ("rescue", rescue, "/apps/personaltest"), ("normal", normal, False),
            ("install", install, False), ("mouse", mouse, False), ("messages", messages, False),
            ("restart", ends(RESTART, "Restart"), False), ("off", ends(SHUT_DOWN, "Shut Down"), False)]
    if a.installer:
        jobs = [("installer", installer, False)]
    if a.only:
        jobs = [j for j in jobs if j[0] in a.only.split(",")]
    return b.run_all(a.image, os.path.abspath(a.out), jobs)


if __name__ == "__main__":
    sys.exit(main())
