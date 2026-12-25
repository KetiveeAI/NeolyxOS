#!/usr/bin/env python3
"""NeolyxOS - what happens when the desktop crashes.

Ends the desktop on purpose, in several ways, and checks what the kernel does
(docs/kernel/proposals/desktop-crash-recovery.md, steps 3 to 6):

  lock     signed in, a crash with unsaved text in Notes: the old picture is
           gone at once, the desktop comes back locked, keys typed meanwhile
           do nothing, only the password opens it, the note is there; no memory
           is lost; the 4th crash gives the text screen, where only R works
  virtio   the same screens on a virtio-gpu display
  busy     a crash while a program runs that does not exit by itself: it is
           ended after 3 seconds, before the desktop comes back
  exit     the desktop exits by itself
  install  a crash in the middle of an app update: afterwards the app is whole
  rescue   a crash in Rescue, started with the browser from the boot menu:
           Rescue comes back, still protected, and does not open it again;
           the 4th crash gives the text screen with R only
  stop     S on the text screen opens Rescue without a restart: a program that
           could use personal files before cannot any more, also after a crash
           of that Rescue
  hang     an endless loop: one line in the log after 10 seconds, nothing is
           ended; none while the desktop is only idle, and again after a restart
  slow     an app update that takes longer than that: logged when it starts
           and stops being slow, and the update is completed
  lost     the same while missed timer interrupts are lost for good: the
           kernel's clock must still measure the right time
  image    the copy of the desktop in memory was changed: it is not started

Needs an image with a desktop that has the crash keys:

  EXTRA_CFLAGS=-DDESKTOP_CRASH_TEST DESKTOP_CRASH_TEST=1 ./build_all.sh clean
  DESKTOP_CRASH_TEST=1 ./rebuild_image.sh

Build it in a copy of the tree, so the test desktop does not end up in yours.
"lock" also needs a disk with the test account:

  scripts/qemu_setup_test.sh --image FILE --keep-disk ACCOUNT_FILE

Usage: scripts/qemu_desktop_crash_test.py [--image FILE] [--account-image FILE]
                                          [--out DIR] [--only NAME]
Exit status: 0 when every check passed, 1 otherwise.
Needs: qemu-system-x86_64 with KVM, OVMF, mtools. Never changes the images.
"""

import argparse
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
import qemu_boot_menu_test as m         # noqa: E402
import qemu_browser_app_test as b       # noqa: E402
import qemu_install_powercut_test as q  # noqa: E402

LOST = ("-global", "kvm-pit.lost_tick_policy=discard")  # KVM repeats missed timer interrupts, computers do not
VIRTIO = ("-vga", "none", "-device", "virtio-vga")
NOTE = "crash test note"
PASSWORD, WRONG = "Neolyx-Beta7", "neolyx-Beta7"    # of qemu_setup_test.sh's throwaway account
UP = b"[DESKTOPD] the desktop is started again"
SIGN_IN = b"[LOCK] sign-in shown"
HUNG = b"[DESKTOPD] WARNING: the desktop has not asked for input for"
AGAIN = b"[DESKTOPD] the desktop asks for input again after"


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


def times(vm, what, n, seconds):
    """Wait until the log has @what @n times"""
    end = time.time() + seconds
    while time.time() < end:
        if vm.text().count(what) >= n:
            return True
        if vm.p.poll() is not None:
            return False
        time.sleep(0.05)
    return False


def typing(vm, text):
    for c in text:
        vm.key({" ": "spc", "-": "minus"}.get(c, "shift-" + c.lower() if c.isupper() else c), 0.05)


def r_restarts(vm, check):
    log = vm.text()
    vm.key("r", 0)
    check(gone(vm, 15), "R restarts the computer")
    new = vm.text()[len(log):]
    check(b"[VFS] All volumes synced" in new and b"[DESKTOPD] restarting" in new, "files saved before the restart")


class Debugger:
    """QEMU's gdb port, as far as it is needed: the machine stands still
    while this is open"""

    def __init__(self, vm):
        path = os.path.join(vm.sockdir, "gdb.sock")
        said = vm.cmd("gdbserver unix:%s,server=on,wait=off" % path, 0.2)
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(10)
        try:
            self.s.connect(path)
        except OSError as e:
            raise RuntimeError("no gdb port: %s %s" % (e, said))
        self.buf = b""
        self.ask("?")

    def ask(self, text):
        self.s.sendall(b"$%s#%02x" % (text.encode(), sum(text.encode()) & 255))
        while True:
            m = re.search(rb"\$([^#]*)#..", self.buf)
            if m:
                self.buf = self.buf[m.end():]
                self.s.sendall(b"+")
                return m.group(1).decode()
            part = self.s.recv(65536)
            if not part:
                raise RuntimeError("the gdb port closed")
            self.buf += part

    def physical(self):
        if self.ask("Qqemu.PhyMemMode:1") != "OK":
            raise RuntimeError("QEMU cannot write physical memory")

    def read(self, at, size):
        said = self.ask("m%x,%x" % (at, size))
        return b"" if said.startswith("E") else bytes.fromhex(said)

    def write(self, at, data):
        for i in range(0, len(data), 1500):
            part = data[i:i + 1500]
            if self.ask("M%x,%x:%s" % (at + i, len(part), part.hex())) != "OK":
                raise RuntimeError("memory at 0x%x cannot be written" % (at + i))

    def go(self):
        self.s.sendall(b"$c#63")
        time.sleep(0.02)

    def halt(self):
        self.s.sendall(b"\x03")
        while not re.search(rb"\$[TS][^#]*#..", self.buf):
            self.buf += self.s.recv(65536)
        self.buf = b""
        self.s.sendall(b"+")

    def close(self):
        self.ask("D")
        self.s.close()


def lock(vm, out, check):
    pic = lambda n: os.path.join(out, "lock-%s.ppm" % n)
    check(vm.wait(SIGN_IN, 10), "sign-in at the start")
    typing(vm, PASSWORD)
    vm.key("ret", 0)
    check(times(vm, b"[LOCK] unlocked", 1, 10), "signed in")
    time.sleep(1)
    b.search(vm, "notes")
    check(vm.wait(b"[PROC] Spawned 'Notes'", 15), "Notes opens")
    time.sleep(2)
    typing(vm, NOTE)
    check(not is_text_screen(picture(vm, pic("before"))), "the desktop is on the screen")
    checks = vm.text().count(b"[LOCK] password check")

    vm.key("f9", 0)
    typing(vm, "r")                         # still typing
    vm.key("ret", 0)
    check(wait_text_screen(vm, pic("gap"), 2), "the old picture is gone")
    typing(vm, "r")
    vm.key("ret", 0)
    check(times(vm, SIGN_IN, 2, 15) and times(vm, q.READY, 2, 15), "the desktop comes back with the sign-in screen")
    time.sleep(1)
    log = vm.text()
    check(b"('desktop') exited with code 142" in log, "it had ended with a page fault")
    check(b"[NOTES] saved before closing" in log, "Notes saved its text")
    check(b"[DESKTOPD] apps ended after the wait: 0" in log, "Notes exited by itself")
    check(b"keys ignored: 0" not in log and log.count(b"[LOCK] password check") == checks,
          "keys typed meanwhile reach nobody")
    check(not is_text_screen(picture(vm, pic("locked"))), "the sign-in screen is drawn")
    spawned = vm.text().count(b"[PROC] Spawned")
    for k in ("meta_l", "meta_l-spc", "ctrl-shift-esc", "esc", "alt-tab"):
        vm.key(k, 0.4)
    check(vm.text().count(b"[PROC] Spawned") == spawned, "keys open nothing while it is locked")
    typing(vm, WRONG)
    vm.key("ret", 0)
    check(times(vm, b"[LOCK] password check", checks + 1, 10), "a wrong password is checked")
    time.sleep(1)
    check(vm.text().count(b"[LOCK] unlocked") == 1, "and refused")
    typing(vm, PASSWORD)
    vm.key("ret", 0)
    check(times(vm, b"[LOCK] unlocked", 2, 10), "the right one opens it")
    time.sleep(1)
    b.search(vm, "notes")
    check(times(vm, b"[PROC] Spawned 'Notes'", 2, 15), "Notes opens again")
    time.sleep(1.5)
    picture(vm, pic("notes"))

    vm.key("f9", 0)
    check(times(vm, SIGN_IN, 3, 15) and times(vm, q.READY, 3, 15), "2nd crash: back at the sign-in screen")
    time.sleep(1)
    vm.key("f9", 0)                         # this time on the sign-in screen
    check(times(vm, SIGN_IN, 4, 15) and times(vm, q.READY, 4, 15), "3rd crash: back at the sign-in screen")
    time.sleep(1)
    vm.key("f9", 0)
    check(vm.wait(b"[DESKTOPD] waiting for R", 15), "4th crash: the text screen")
    check(vm.text().count(UP) == 3, "3 restarts and no more")
    free = [int(n) for n in re.findall(rb"\[DESKTOPD\] free memory pages: (\d+)", vm.text())]
    q.log("free memory pages after each crash: %s" % free)
    check(len(free) == 4 and free[0] - free[3] <= 64, "no memory is lost from one restart to the next")
    for k in ("a", "ret", "spc", "esc", "ctrl-alt-delete"):
        vm.key(k, 0.1)
    vm.cmd("mouse_move 50 50", 1)
    check(vm.p.poll() is None and b"R pressed" not in vm.text(), "other keys and the mouse do nothing")
    check(is_text_screen(picture(vm, pic("stop"))), "the text stays")
    r_restarts(vm, check)
    listing = subprocess.run(["mdir", "-b", "-/", "-i", vm.image, "::/Users"],
                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout.decode("latin1")
    names = [n.strip() for n in listing.splitlines() if NOTE in n]
    text = subprocess.run(["mtype", "-i", vm.image, names[0]], stdout=subprocess.PIPE).stdout if names else b""
    check(NOTE.encode() in text, "the note is on the disk")


def virtio(vm, out, check):
    check(b"[VIRTIO-GPU]" in vm.text(), "the virtio display is there")
    for n in (2, 3, 4):
        vm.key("f9", 0)
        if n == 2:
            check(wait_text_screen(vm, os.path.join(out, "virtio-gap.ppm"), 2), "the text is on the virtio display")
        check(times(vm, q.READY, n, 15), "crash %d: the desktop is back" % (n - 1))
        time.sleep(1)
    check(not is_text_screen(picture(vm, os.path.join(out, "virtio-back.ppm"))), "it is on the virtio display")
    vm.key("f9", 0)
    check(vm.wait(b"[DESKTOPD] waiting for R", 15), "4th crash: the text screen")
    check(is_text_screen(picture(vm, os.path.join(out, "virtio-stop.ppm"))), "its text is on the virtio display")
    r_restarts(vm, check)


def busy(vm, out, check):
    check(b.drawer_start(vm, "/apps/ticker") and vm.wait(b"[PROC] Spawned 'ticker'", 15), "ticker runs")
    time.sleep(1)
    vm.key("f9", 0)
    check(wait_text_screen(vm, os.path.join(out, "busy-closing.ppm"), 2), "'Apps are closing' is shown")
    check(b"apps ended after the wait" not in vm.text(), "it is shown while apps still run")
    check(times(vm, q.READY, 2, 15), "the desktop comes back")
    log = vm.text()
    check(b"[DESKTOPD] apps ended after the wait: 1" in log and b"could not be ended" not in log,
          "the program that stayed was ended")
    check(0 <= log.find(b"('ticker') exited") < log.find(UP) or
          b"[TICKER]" not in log[log.find(UP):], "it did not outlive the old desktop")
    time.sleep(3)
    check(b"[TICKER]" not in vm.text()[len(log):], "and does not run any more")


def leaves(vm, out, check):
    vm.key("f11", 0)
    check(vm.wait(b"('desktop') exited with code 3", 10), "the desktop exits")
    check(times(vm, q.READY, 2, 15), "it comes back")
    time.sleep(1)
    check(not is_text_screen(picture(vm, os.path.join(out, "exit-back.ppm"))), "it is on the screen")


def desktop_code(vm, check):
    """The part of the desktop that may be executed: address, content"""
    elf = subprocess.run(["mtype", "-i", vm.image, "::/EFI/BOOT/desktop.elf"], stdout=subprocess.PIPE).stdout
    at, count = struct.unpack_from("<Q", elf, 32)[0], struct.unpack_from("<H", elf, 56)[0]
    code = None
    for i in range(count):
        kind, flags, off, addr, _, size = struct.unpack_from("<IIQQQQ", elf, at + i * 56)
        if kind == 1 and flags & 1:
            code = addr, elf[off:off + size]
    check(code is not None, "the desktop's code is found")
    return code


def destroy(vm, code):
    """Overwrite the desktop's code while it runs. Returns whether it was hit"""
    addr, content = code
    dbg = Debugger(vm)
    hit = False
    for _ in range(300):                    # until the desktop is the process that runs
        if dbg.read(addr, 64) == content[:64]:
            hit = True
            break
        dbg.go()
        dbg.halt()
    if hit:                                 # hlt, which no program may use; one byte, so it fits anywhere
        dbg.write(addr, b"\xf4" * len(content))
    dbg.close()
    return hit


def install(vm, out, check):
    """The desktop does not look at keys while it installs, so its code is
    overwritten in the middle of it"""
    code = desktop_code(vm, check)
    disk = q.Volume(vm.image)
    said = vm.start_install()
    check(said is None, "an update is started" + (": " + said if said else ""))
    end = time.time() + 60
    while not disk.staged() and time.time() < end:
        time.sleep(0.02)
    check(disk.staged(), "the new version is being written")
    hit = destroy(vm, code)
    vm.write_limit(0)
    disk.close()
    check(hit, "the desktop was hit in the middle of it")
    check(times(vm, b"('desktop') exited with code 141", 1, 15), "it ended with a protection fault")
    log = vm.text()
    check(b"nxinstall: updated /Applications/CutTest.app" not in log, "the update was not finished")
    check(times(vm, q.READY, 2, 20), "the desktop comes back")
    new = vm.text()[log.find(b"('desktop') exited"):]
    check(b"cleaned up an interrupted install of /Applications/CutTest.app" in new, "and cleans up")
    check(b"[DRAWER] Found installed app /Applications/CutTest.app" in new, "the app is in the drawer")
    time.sleep(1)
    versions = []
    for name in q.FILES:
        versions.append(subprocess.run(["mtype", "-i", vm.image, "::/Applications/%s/%s" % (q.APP, name)],
                                       stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout)
    whole = [v for v in (1, 2) if all(
        got == open(os.path.join(vm.work, "v%d" % v, q.APP, name), "rb").read() for got, name in zip(versions, q.FILES))]
    check(len(whole) == 1, "the app is one whole version: %s" % whole)


def rescue(vm, out, check):
    if not check(b.open_boot_menu(vm), "F2 shows the boot menu"):
        return
    b.pick(vm, 2)                           # the browser in Rescue
    check(vm.wait(b"[RESCUE] NeolyxOS Rescue", 60) and vm.wait(q.READY, 30), "Rescue starts")
    check(b"personal files are hidden from programs" in vm.text(), "protection is on")
    check(vm.wait(b"[PERSONAL] done", 30), "a program runs in the browser's place")
    time.sleep(1)
    vm.key("f9", 0)
    check(times(vm, b"[RESCUE] NeolyxOS Rescue", 2, 15) and times(vm, q.READY, 2, 15), "Rescue comes back")
    time.sleep(5)
    log = vm.text()
    check(b"[PERSONAL]" not in log[log.find(UP):], "it does not open the browser again")
    check(SIGN_IN not in log, "it is still Rescue")
    picture(vm, os.path.join(out, "rescue-back.ppm"))
    for n in (3, 4):
        vm.key("f9", 0)
        check(times(vm, q.READY, n, 15), "crash %d: Rescue comes back" % (n - 1))
        time.sleep(1)
    vm.key("f9", 0)
    check(vm.wait(b"[DESKTOPD] waiting for R", 15), "4th crash: the text screen")
    check(b"waiting for R or S" not in vm.text(), "Rescue is not offered again")
    s_does_nothing(vm, check)
    check(is_text_screen(picture(vm, os.path.join(out, "rescue-stop.ppm"))), "the text is shown")
    r_restarts(vm, check)


def s_does_nothing(vm, check):
    starts = vm.text().count(UP)
    vm.key("s", 1)
    check(b"S pressed" not in vm.text() and vm.text().count(UP) == starts, "S does nothing")


def personal(log):
    """What /apps/personaltest said in this part of the log"""
    return dict(l[len("[PERSONAL] "):].strip().split(": ") for l in log.decode("latin1").splitlines()
                if l.startswith("[PERSONAL] ") and ": " in l)


def stop_to_rescue(vm, out, check):
    check(b.drawer_start(vm, "/apps/personaltest") and vm.wait(b"[PERSONAL] done", 15), "a program runs")
    said = personal(vm.text())
    check(said.get("read a file") == "yes" and said.get("list /Users") == "yes", "it can use personal files")
    for n in (2, 3, 4):
        vm.key("f9", 0)
        check(times(vm, q.READY, n, 15), "crash %d: the desktop is back" % (n - 1))
        time.sleep(1)
    vm.key("f9", 0)
    vm.key("s", 0)                          # still typing
    check(vm.wait(b"[DESKTOPD] waiting for R or S", 15), "4th crash: the text screen with R and S")
    check(b"S pressed" not in vm.text(), "an S typed before does not count")
    check(is_text_screen(picture(vm, os.path.join(out, "stop-screen.ppm"))), "the text is shown")
    files = m.names(vm.image, m.NOTES)

    vm.key("s", 0)
    check(vm.wait(b"[RESCUE] NeolyxOS Rescue", 15) and times(vm, q.READY, 5, 15), "S opens Rescue")
    log = vm.text()
    log = log[log.find(b"[DESKTOPD] S pressed"):]
    check(b"NeolyxOS detected" not in log, "without a restart")
    check(0 <= log.find(b"personal files are hidden from programs") < log.find(UP), "personal files were hidden first")
    check(times(vm, b"[RESCUE] network connection is up", 1, 60), "it has a network connection")
    time.sleep(1)
    check(not is_text_screen(picture(vm, os.path.join(out, "stop-rescue.ppm"))), "the Rescue screen is drawn")
    for k in ("meta_l", "meta_l-spc", "ctrl-shift-esc", "alt-tab"):
        vm.key(k, 0.4)
    spawned = vm.text().count(b"[PROC] Spawned 'personaltest'")
    check(spawned == 1, "keys open no other program")
    for turn in (1, 2):                     # the 2nd time after a crash of this Rescue
        vm.key("ret", 0)                    # the chosen item is the browser
        check(times(vm, b"[PERSONAL] done", 1 + turn, 20), "a program runs in the browser's place")
        said = personal(vm.text()[vm.text().rfind(b"[RESCUE] starting the browser"):])
        q.log("in Rescue: " + str(said))
        check(said.pop("use the temporary folder", "") == "yes", "it can use the temporary folder")
        check(len(said) == 10 and set(said.values()) == {"no"}, "it gets at no personal file any more")
        if turn == 1:
            time.sleep(1)
            vm.key("f9", 0)
            check(times(vm, b"[RESCUE] NeolyxOS Rescue", 2, 15) and times(vm, q.READY, 6, 15), "Rescue comes back after a crash")
            check(times(vm, b"[RESCUE] network connection is up", 2, 60), "with a network connection")
            time.sleep(1)
    vm.kill()
    check(m.names(vm.image, m.NOTES) == files, "no personal file was added, moved or deleted")


def gaps(vm, what):
    """The milliseconds without a question for input in these log lines"""
    return [int(n) for n in re.findall(re.escape(what) + rb" (\d+) ms", vm.text())]


def hang(vm, out, check):
    code = desktop_code(vm, check)
    time.sleep(12)
    check(not gaps(vm, HUNG), "an idle desktop is not reported")
    vm.key("f10", 0)
    check(vm.wait(b"[CRASHTEST] endless loop", 5) and times(vm, HUNG, 1, 15), "an endless loop is reported")
    said = gaps(vm, HUNG)
    q.log("hang: %s" % said)
    check(len(said) == 1 and 10000 <= said[0] < 12500, "after 10 seconds")
    time.sleep(12)
    check(len(gaps(vm, HUNG)) == 1, "once, not again and again")
    check(b"[DESKTOPD] the desktop ended" not in vm.text(), "it is not ended")
    check(destroy(vm, code) and times(vm, q.READY, 2, 20), "when it does end, it comes back")
    time.sleep(1.5)
    check(not gaps(vm, AGAIN), "the new one is not taken for the old one")
    vm.key("f10", 0)
    check(times(vm, HUNG, 2, 15), "a hang of the new one is reported too")


def slow(vm, out, check):
    said = vm.start_install()
    check(said is None, "an update is started" + (": " + said if said else ""))
    start = time.time()
    vm.write_limit(1)                       # one write a second, with nearly all of them still to do
    time.sleep(16)
    check(b"nxinstall: updated" not in vm.text(), "it takes long")
    vm.write_limit(0)
    check(vm.wait(b"nxinstall: updated /Applications/CutTest.app", 30), "the update is completed")
    check(times(vm, AGAIN, 1, 10), "the long gap is reported")
    took = (time.time() - start) * 1000
    before, after = gaps(vm, HUNG), gaps(vm, AGAIN)
    q.log("slow: %s, again after %s, at most %d" % (before, after, took))
    check(len(before) <= 1 and len(after) == 1 and 15000 <= after[0] <= took + 1000, "with its real length, once")
    check(b"[DESKTOPD] the desktop ended" not in vm.text(), "the desktop was not ended")


def image(vm, out, check):
    m = re.search(rb"Desktop image reserved: 0x([0-9A-Fa-f]+)", vm.text())
    check(m is not None, "the place of the image is known")
    dbg = Debugger(vm)
    dbg.physical()
    at = int(m.group(1), 16)
    check(dbg.read(at, 4) == b"\x7fELF", "it is there")
    old = dbg.read(at + 0x200000, 1)
    dbg.write(at + 0x200000, bytes([old[0] ^ 1]))       # one bit
    dbg.close()
    vm.key("f9", 0)
    check(vm.wait(b"[DESKTOPD] waiting for R", 15), "the text screen waits for a key")
    log = vm.text()
    check(b"desktop image in memory has changed" in log and UP not in log, "a changed image is not started")
    check(is_text_screen(picture(vm, os.path.join(out, "image-stop.ppm"))), "the text is shown")
    s_does_nothing(vm, check)               # Rescue would be the same image
    r_restarts(vm, check)


TESTS = (("lock", lock, ()), ("virtio", virtio, VIRTIO), ("busy", busy, ()), ("exit", leaves, ()),
         ("install", install, ()), ("rescue", rescue, ()), ("stop", stop_to_rescue, ()),
         ("hang", hang, ()), ("slow", slow, ()), ("lost", slow, LOST), ("image", image, ()))


def disk_for(name, a, work):
    """A private disk for one test"""
    if name in ("install", "slow", "lost"):
        return q.make_image(a.image, work)
    if name == "rescue":
        return b.make_image(a.image, work, "disk.img", "/apps/personaltest")
    if name == "stop":
        disk = b.make_image(a.image, work, "disk.img", "/apps/personaltest")
        m.personal_files(disk, work)
        return disk
    disk = os.path.join(work, "disk.img")
    if name == "lock":                      # the account, with the system under test
        shutil.copy(a.account_image, disk)
        for path in ("/EFI/BOOT/kernel.bin", "/kernel.bin", "/EFI/BOOT/desktop.elf"):
            part = os.path.join(work, "part")
            q.run("mcopy", "-o", "-i", a.image, "::" + path, part)
            q.run("mcopy", "-o", "-i", disk, part, "::" + path)
        return disk
    shutil.copy(a.image, disk)
    subprocess.run(["mmd", "-i", disk, "::/System/Config"], stdin=subprocess.DEVNULL,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)   # may exist
    q.run("mcopy", "-o", "-i", disk, "-", "::/System/Config/setup_complete.nlc", input=b"[setup]\n")
    return disk


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--account-image", help="a disk with the test account, for \"lock\"")
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-desktop-crash"))
    ap.add_argument("--only", choices=[t[0] for t in TESTS])
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    desktop = subprocess.run(["mtype", "-i", a.image, "::/EFI/BOOT/desktop.elf"], stdout=subprocess.PIPE).stdout
    if b"[CRASHTEST]" not in desktop:
        q.stop("the desktop on this image has no crash keys (see --help)")
    if a.only in (None, "lock") and not (a.account_image and os.path.isfile(a.account_image)):
        q.stop("\"lock\" needs --account-image (see --help)")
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
            return ok

        work = tempfile.mkdtemp(prefix="crash-", dir=out)
        vm = None
        try:
            disk = disk_for(name, a, work)
            wait_for_other_vms()
            vm = q.Vm(disk, os.path.join(out, name + ".log"), work, extra)
            vm.work = work
            if name != "rescue":            # that one goes to the boot menu first
                check(vm.wait(q.READY, 60), "the desktop is up")
                check(vm.wait(b"[DESKTOPD] watching the desktop", 1), "it is watched")
                time.sleep(1.5)
            test(vm, out, check)
            if name not in ("hang", "slow", "lost"):
                check(HUNG not in vm.text() and AGAIN not in vm.text(), "no hang is reported")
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
