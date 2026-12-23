#!/usr/bin/env python3
"""
NeolyxOS - removing an installed app as a user does (S7, RC1 item 21).

A small test app (CutTest) is on the image. In the app drawer it is selected
with the arrow keys and Delete is pressed. The desktop's dialog is answered:
Enter first, which must not remove anything, then a click on Remove. The
folder must be gone from the disk, also after another start, with nothing
left over, no other app touched and a volume fsck.fat finds sound. The rules
the user set for it (App Permissions) stay when the removal is cancelled and
go with the app; those of an app that is not installed go at the start.

Usage: scripts/qemu_uninstall_test.py [--image FILE] [--out DIR]
  --image FILE  image from build_all.sh and rebuild_image.sh (never written)
  --out DIR     serial logs, dialog.ppm (default: build/qemu-uninstall)
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
One VM at a time, 1 GB of memory, under a minute. Needs the same programs as
qemu_install_powercut_test.py, whose VM and disk code it uses.

Copyright (c) 2025-2026 KetiveeAI
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time
import zlib

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_install_powercut_test as q  # noqa: E402

REMOVE_BUTTON = q.DIALOG_BUTTON     # the right one of two, same dialog size


def folder(image, name):
    vol = q.Volume(image)
    try:
        top = {k.upper(): v for k, v in vol.listing(vol.root).items()}
        return sorted(n for n in vol.listing(top[name][0]) if n not in (".", ".."))
    finally:
        vol.close()


POLICY = "::/System/Config/app_policy.nlc"
KEPT = b"rule files deny /apps/Path\n"
OURS = b"rule files deny /Applications/CutTest.app/bin/cuttest\n"
GONE = b"rule network allow /Applications/Gone.app/bin/gone\n"


def put_rules(image):
    text = b"nxpolicy 1\n" + KEPT + OURS + GONE
    q.run("mcopy", "-o", "-i", image, "-", POLICY, input=text + b"checksum crc32 %08x\n" % zlib.crc32(text))


def rules(image):
    return q.run("mtype", "-i", image, POLICY)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-uninstall"))
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    os.makedirs(a.out, exist_ok=True)
    work = tempfile.mkdtemp(prefix="nx-uninstall-")
    vm, bad = None, []

    def check(ok, what):
        q.log(("ok    " if ok else "FAIL  ") + what)
        if not ok:
            bad.append(what)
        return ok

    try:
        image = q.make_image(a.image, work)
        others = [n for n in folder(image, "APPLICATIONS") if n != q.APP]
        programs = folder(image, "APPS")
        put_rules(image)
        vm = q.Vm(image, os.path.join(a.out, "remove.log"), work)
        if not check(vm.wait(q.READY, 60), "the desktop starts"):
            return 1
        check(b"[DRAWER] Found installed app /Applications/CutTest.app" in vm.text(), "the app is in the drawer")
        vm.key("meta_l", 2)
        # Installed bundles are the last entries, CutTest the only one
        for _ in range(80):
            vm.key("right", 0.03)
        vm.key("delete", 1.5)
        shot = os.path.join(os.path.abspath(a.out), "dialog.ppm")
        vm.cmd("screendump " + shot, 0.5)
        if not check(b"waiting for the user to confirm the removal of org.neolyx.test.cuttest" in vm.text(),
                     "Delete asks about the selected app"):
            return 1
        vm.key("ret", 1)
        check(b"removal cancelled" in vm.text() and q.APP in folder(image, "APPLICATIONS"), "Enter does not remove it")
        now = rules(image)
        check(KEPT in now and OURS in now, "its permissions are still there")
        check(GONE not in now, "those of an app that is not installed were forgotten at the start")
        if b"removal cancelled" in vm.text():
            vm.key("delete", 1.5)
        vm.click(*REMOVE_BUTTON)
        check(vm.wait(b"nxinstall: removed /Applications/CutTest.app", 20), "a click on Remove removes it")
        time.sleep(1)
        vm.cmd("screendump " + os.path.join(os.path.abspath(a.out), "removed.ppm"), 0.5)
        vm.kill()
        check(folder(image, "APPLICATIONS") == others, "nothing of it is left, no other app is touched")
        now = rules(image)
        check(KEPT in now and OURS not in now, "its permissions are gone, those of another app are not")
        vm = q.Vm(image, os.path.join(a.out, "after.log"), work)
        check(vm.wait(q.READY, 60), "the desktop starts again")
        text = vm.text()
        vm.kill()
        check(b"/Applications/CutTest.app" not in text, "it is not back after a restart")
        check(folder(image, "APPLICATIONS") == others and folder(image, "APPS") == programs, "the disk still agrees")
        fsck = subprocess.run(["fsck.fat", "-n", image], stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout.decode("latin1")
        check(not any(w in fsck for w in ("share clusters", "Bad", "Truncat", "Start cluster", "Contains a free")), "fsck.fat finds the volume sound")
    finally:
        if vm:
            vm.kill()
        shutil.rmtree(work, ignore_errors=True)
    q.log("RESULT: " + ("FAIL" if bad else "PASS"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
