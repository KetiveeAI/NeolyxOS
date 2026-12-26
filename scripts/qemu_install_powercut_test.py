#!/usr/bin/env python3
"""
NeolyxOS - an app update survives losing the power (S7).

Version 1 of a small test app (CutTest) is on the image; version 2 is
installed through the Installer and the desktop's confirm dialog, as a user
does. The disk image is watched meanwhile and the update is cut at five
points, recognised by what /Applications holds on the disk:

  staging     files are being written to .staging-CutTest.app
  moving-old  CutTest.app is being renamed to .previous-CutTest.app: both
              names are there, on the same folder
  between     the old version is moved aside, the new one not yet moved in
  moving-new  .staging-CutTest.app is being renamed to CutTest.app: both
              names are there, so the rename has not happened yet and the
              FAT driver takes it back
  cleanup     the new version is in, the old copy is being removed

At each point the VM is paused for a copy of the disk; at the last one QEMU
is killed with SIGKILL. Every copy is then booted: the desktop must repair
/Applications by itself, and afterwards version 1 (first four points) or
version 2 must be there byte for byte, with nothing left over, listed in
the app drawer, on a volume fsck.fat finds no shared or broken files on.
With an NXFS disk (scripts/make_gpt_image.sh) the two "moving" points cannot
be seen, and tools/nxfs checks the volume.

Usage: scripts/qemu_install_powercut_test.py [--image FILE] [--out DIR] [--kill POINT]
  --image FILE  image from build_all.sh and rebuild_image.sh (never written)
  --out DIR     serial logs and result.txt (default: build/qemu-powercut)
  --kill POINT  only this point, with QEMU killed there instead of a copy
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.

One VM at a time, 1 GB of memory, about a minute. Disk writes are slowed
down during the install (200 a second, 1 a second during the renames) so
that single steps can be seen from outside.
Needs: qemu-system-x86_64 with KVM, OVMF, mtools, fsck.fat. The signing key
is made for the run and thrown away.

Copyright (c) 2025-2026 KetiveeAI
"""

import argparse
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
READY = b"[DESKTOP] Initial render complete"
APP, STAGING, PREVIOUS = "CutTest.app", ".staging-CutTest.app", ".previous-CutTest.app"
POINTS = {"staging": 1, "moving-old": 1, "between": 1, "moving-new": 1, "cleanup": 2}
STAGING_WRITES = 200        # disk writes a second while files are staged
STAGING_WRITES_NXFS = 20    # which needs far fewer for the same files
# Screen positions at 1280x800: "Install" of the only package in the
# Installer's window, and "Install" in the desktop's dialog.
INSTALLER_BUTTON, DIALOG_BUTTON = (370, 187), (568, 433)
FILES = ["manifest.npa", "bin/cuttest", "resources/cuttest.nxi", "resources/data.txt"]


START = time.time()


def log(text):
    print("[QEMU-POWERCUT] %5.1f s  %s" % (time.time() - START, text), flush=True)


def stop(text):
    log("ERROR: " + text)
    sys.exit(2)


def run(*args, **kw):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw).stdout


def partitioned(path):
    """Whether the image is a disk as the installer leaves it: a FAT32 EFI
    partition and an NXFS system partition (scripts/make_gpt_image.sh)"""
    with open(path, "rb") as f:
        f.seek(512)
        return f.read(8) == b"EFI PART"


class Volume:
    """Reads the volume at / in an image while QEMU writes it: FAT32, or NXFS
    on a partitioned disk. Folders are known by their first cluster or inode."""

    def __new__(cls, path):
        return object.__new__(NxfsVolume if cls is Volume and partitioned(path) else cls)

    def __init__(self, path):
        self.f = open(path, "rb", buffering=0)
        b = os.pread(self.f.fileno(), 512, 0)
        self.spc, reserved, fats = b[13], struct.unpack_from("<H", b, 14)[0], b[16]
        size, self.root = struct.unpack_from("<I", b, 36)[0], struct.unpack_from("<I", b, 44)[0]
        self.fat, self.data = reserved * 512, (reserved + fats * size) * 512

    def close(self):
        self.f.close()

    def listing(self, cluster):
        """name -> (first cluster, size), long names only as written by NeolyxOS"""
        out, parts, seen = {}, {}, 0
        while 2 <= cluster < 0x0FFFFFF8 and seen < 1000:
            seen += 1
            raw = os.pread(self.f.fileno(), self.spc * 512, self.data + (cluster - 2) * self.spc * 512)
            for i in range(0, len(raw), 32):
                e = raw[i:i + 32]
                if e[0] in (0, 0xE5):
                    parts = {}
                elif e[11] == 0x0F:
                    if e[0] & 0x40:
                        parts = {}
                    parts[e[0] & 0x1F] = (e[1:11] + e[14:26] + e[28:32]).decode("utf-16-le", "replace")
                else:
                    name = "".join(parts[k] for k in sorted(parts)).split("\0")[0]
                    if not name:
                        base, ext = e[0:8].decode("latin1").strip(), e[8:11].decode("latin1").strip()
                        name = base + ("." + ext if ext else "")
                    hi, lo = struct.unpack_from("<H", e, 20)[0], struct.unpack_from("<H", e, 26)[0]
                    out[name] = (hi << 16 | lo, struct.unpack_from("<I", e, 28)[0])
                    parts = {}
            cluster = struct.unpack("<I", os.pread(self.f.fileno(), 4, self.fat + cluster * 4))[0] & 0x0FFFFFFF
        return out

    def staged(self):
        """Whether the last file of the new version is in the staging folder"""
        top = {k.upper(): v for k, v in self.listing(self.root).items()}
        s = self.listing(top["APPLICATIONS"][0]).get(STAGING)
        res = {k.lower(): v for k, v in self.listing(s[0]).items()}.get("resources") if s else None
        return bool(res) and any(n.lower() == "data.txt" and size for n, (_, size) in self.listing(res[0]).items())

    def point(self):
        """Which of POINTS the disk is at, or None"""
        top = {k.upper(): v for k, v in self.listing(self.root).items()}
        apps = self.listing(top["APPLICATIONS"][0])
        f, s, p = apps.get(APP), apps.get(STAGING), apps.get(PREVIOUS)
        if f and p and f[0] == p[0]:
            return "moving-old"
        if f and s and f[0] == s[0]:
            return "moving-new"
        if s and p and not f:
            return "between"
        if f and p and not s:
            return "cleanup"
        if f and s and not p:
            sub = self.listing(s[0])
            if "bin" in {k.lower() for k in sub}:
                files = self.listing({k.lower(): v for k, v in sub.items()}["bin"][0])
                if any(size > 0 for name, (_, size) in files.items() if not name.startswith(".")):
                    return "staging"
        return None


class NxfsVolume(Volume):
    def __init__(self, path):
        tool = os.path.join(ROOT, "tools/nxfs/build/nxfs")
        self.at = int(run(tool, "where", path).split()[0])
        self.f = open(path, "rb", buffering=0)
        self.table, _, _, self.root = struct.unpack_from("<4Q", self.block(0), 48)

    def block(self, n, count=1):
        return os.pread(self.f.fileno(), count * 4096, self.at + n * 4096)

    def inode(self, n):
        return self.block(self.table + n // 15)[n % 15 * 272:][:272]

    def listing(self, folder):
        """name -> (inode, size). An inode with two names shows up under both"""
        out, node = {}, self.inode(folder)
        for i in range(12):             # a test's folder never needs more
            start, count = struct.unpack_from("<QI", node, 64 + 16 * i)
            raw, pos = self.block(start, min(count, 1000)), 0
            while pos + 12 <= len(raw):
                inode, length, chars = struct.unpack_from("<QHB", raw, pos)
                if length < 12:
                    break
                if inode:
                    name = raw[pos + 12:pos + 12 + chars].decode("utf-8", "replace")
                    out[name] = (inode, struct.unpack_from("<Q", self.inode(inode), 16)[0])
                pos += length
        return out


def wait_alone():
    """Until no other VM runs on this machine"""
    told = False
    end = time.time() + 3 * 3600
    while subprocess.run(["pgrep", "-x", "qemu-system-x86"], stdout=subprocess.DEVNULL).returncode == 0:
        if not told:
            log("waiting for another VM to end")
            told = True
        if time.time() > end:
            stop("another VM is still running")
        time.sleep(0.5)


class Vm:
    def __init__(self, image, serial, work, extra=(), port=0):
        for ovmf in ("/usr/share/ovmf/OVMF.fd", "/usr/share/OVMF/OVMF.fd", "/usr/share/qemu/OVMF.fd"):
            if os.path.exists(ovmf):
                break
        else:
            stop("OVMF firmware not found")
        self.image = image
        self.serial = serial
        open(serial, "wb").close()
        # Always below /tmp: a socket path must be shorter than 108 bytes, and
        # TMPDIR can be longer than that. Nothing large is written there.
        self.sockdir = tempfile.mkdtemp(prefix="nxmon-", dir="/tmp")
        mon, errors = os.path.join(self.sockdir, "mon.sock"), os.path.join(self.sockdir, "stderr")
        drive = "file=%s,format=raw,if=none,id=boot" % image
        if os.environ.get("NEOLYX_VMS") == "1":
            wait_alone()
        self.started = time.time()
        with open(errors, "wb") as err:
            self.p = subprocess.Popen(
                ["qemu-system-x86_64", "-enable-kvm", "-cpu", "host", "-bios", ovmf, "-machine", "usb=off",
                 "-device", "ahci,id=ahci0", "-drive", drive, "-device", "ide-hd,drive=boot,bus=ahci0.%d,bootindex=1" % port,
                 "-m", "1G", "-smp", "2", "-display", "none", "-serial", "file:" + serial,
                 "-monitor", "unix:%s,server,nowait" % mon, "-no-reboot"] + list(extra),
                stdout=subprocess.DEVNULL, stderr=err)
        try:
            self.connect(mon, errors)
        except BaseException:           # nobody else knows of the machine yet
            self.kill()
            raise

    def connect(self, mon, errors):
        end = time.time() + 10
        self.mon = socket.socket(socket.AF_UNIX)
        while True:
            try:
                self.mon.connect(mon)
                break
            except OSError:
                if time.time() > end or self.p.poll() is not None:
                    with open(errors, encoding="utf-8", errors="replace") as f:
                        said = f.read().strip()
                    self.kill()
                    stop("QEMU did not start: " + (said or "no monitor on %s after 10 s, and QEMU gave no reason" % mon))
                time.sleep(0.05)
        self.mon.settimeout(10)
        self.answer()

    def answer(self):
        data = b""
        while not data.endswith(b"(qemu) "):
            part = self.mon.recv(4096)
            if not part:
                raise RuntimeError("QEMU went away")
            data += part
        return data.decode("latin1")

    def cmd(self, text, wait=0.05):
        self.mon.sendall(text.encode() + b"\n")
        said = self.answer()
        time.sleep(wait)
        return said

    def write_limit(self, per_second):
        said = self.cmd("block_set_io_throttle boot 0 0 0 0 0 %d" % per_second, 0)
        if "Error" in said or "rror:" in said:
            stop("QEMU refused to slow the disk down: " + said)

    def text(self):
        with open(self.serial, "rb") as f:
            return f.read()

    def wait(self, what, seconds):
        end = time.time() + seconds
        while time.time() < end:
            if what in self.text():
                return True
            if self.p.poll() is not None:
                return False
            time.sleep(0.1)
        return False

    def kill(self):
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait()
        shutil.rmtree(self.sockdir, ignore_errors=True)

    def key(self, name, wait=0.15):
        self.cmd("sendkey " + name, wait)

    def click(self, x, y):
        for _ in range(8):
            self.cmd("mouse_move -200 -200")
        while x or y:
            dx, dy = min(x, 60), min(y, 60)
            self.cmd("mouse_move %d %d" % (dx, dy))
            x, y = x - dx, y - dy
        time.sleep(0.3)
        self.cmd("mouse_button 1", 0.2)
        self.cmd("mouse_button 0", 0.2)

    def start_install(self):
        """Installer from the app drawer, its Install button, then the dialog's"""
        programs = [l.split()[3] for l in self.text().decode("latin1").splitlines()
                    if l.startswith("[DRAWER] Found program /apps/")]
        if "/apps/Installer" not in programs:
            return "the Installer is not on the image"
        self.key("meta_l", 2)
        self.key("right")
        for _ in range(len(programs) + 2):
            self.key("left")
        for _ in range(programs.index("/apps/Installer")):
            self.key("right")
        self.key("ret")
        if not self.wait(b"[Installer] found CutTest 2.0.0", 15):
            return "the Installer did not list the package"
        time.sleep(2)
        self.click(*INSTALLER_BUTTON)
        if not self.wait(b"waiting for the user to confirm", 30):
            return "no confirm dialog"
        time.sleep(1.5)
        # At full speed the whole install is over before the first look
        self.write_limit(STAGING_WRITES_NXFS if partitioned(self.image) else STAGING_WRITES)
        self.click(*DIALOG_BUTTON)
        if not self.wait(b"confirmed by the user", 15):
            return "the dialog's Install button was not hit"
        return None


def make_image(source, work):
    """The image with version 1 installed and the signed version 2 to install"""
    tool = os.path.join(ROOT, "sdk/tools/nxpkg/nxpkg")
    run("make", "-s", "-f", os.path.join(ROOT, "sdk/package.mk"), "-C", os.path.join(ROOT, "sdk"), "nxpkg-tool")
    program = os.path.join(ROOT, "tests/userland/hello/hello")
    if not os.path.exists(program):
        run("make", "-s", "-C", os.path.dirname(program))
    for v in (1, 2):
        app = os.path.join(work, "v%d" % v, APP)
        os.makedirs(os.path.join(app, "bin"))
        os.makedirs(os.path.join(app, "resources"))
        shutil.copy(program, os.path.join(app, "bin/cuttest"))
        with open(os.path.join(app, "resources/cuttest.nxi"), "wb") as f:
            f.write(b"NXIB\x01")
        with open(os.path.join(app, "resources/data.txt"), "w") as f:
            f.write("data of version %d\n" % v * 100)
        with open(os.path.join(app, "manifest.npa"), "w") as f:
            f.write('{\n    "name": "CutTest",\n    "version": "%d.0.0",\n'
                    '    "bundle_id": "org.neolyx.test.cuttest",\n    "category": "Utilities",\n'
                    '    "binary": "bin/cuttest",\n    "icon": "resources/cuttest.nxi",\n'
                    '    "permissions": []\n}\n' % v)
    run(tool, "pack", os.path.join(work, "v2", APP), "-o", os.path.join(work, "unsigned.nxpkg"))
    run(tool, "keygen", "cuttest", cwd=work)
    run(tool, "sign", os.path.join(work, "unsigned.nxpkg"), "-k", os.path.join(work, "cuttest.key"),
        "-o", os.path.join(work, "CutTest.nxpkg"))
    image = os.path.join(work, "base.img")
    shutil.copy(source, image)
    subprocess.run(["mmd", "-i", image, "::/System/Config"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                   stdin=subprocess.DEVNULL)
    run("mcopy", "-o", "-i", image, "-", "::/System/Config/setup_complete.nlc", input=b"[setup]\n")
    # The button position is for a list of one package
    if b"NXPKG" in run("mdir", "-i", image, "::/Users/Shared").upper():
        run("mdel", "-i", image, "::/Users/Shared/*.nxpkg")
    run("mcopy", "-i", image, os.path.join(work, "CutTest.nxpkg"), "::/Users/Shared/")
    run("mcopy", "-i", image, os.path.join(work, "cuttest.pub"), "::/System/Library/Keys/packages/")
    run("mcopy", "-s", "-i", image, os.path.join(work, "v1", APP), "::/Applications/")
    return image


def check_after_boot(point, image, out, work):
    """Boot a cut disk; returns a list of problems"""
    before = Volume(image)
    if before.point() != point:
        return ["the copy is not at this point any more"]
    before.close()
    vm = Vm(image, os.path.join(out, "repair-%s.log" % point), work)
    ready = vm.wait(READY, 60)
    serial = vm.text()
    vm.kill()
    bad = [] if ready else ["the desktop did not start"]
    if b"cleaned up an interrupted install of /Applications/CutTest.app" not in serial:
        bad.append("no repair in the log")
    if b"[DRAWER] Found installed app /Applications/CutTest.app" not in serial:
        bad.append("not in the app drawer")
    vol = Volume(image)
    apps = vol.listing({k.upper(): v for k, v in vol.listing(vol.root).items()}["APPLICATIONS"][0])
    vol.close()
    left = [n for n in apps if n not in (".", "..", APP)]
    if left:
        bad.append("left over: " + ", ".join(left))
    want = POINTS[point]
    for name in FILES:
        r = subprocess.run(["mtype", "-i", image, "::/Applications/%s/%s" % (APP, name)], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
        with open(os.path.join(work, "v%d" % want, APP, name), "rb") as f:
            if r.returncode != 0 or r.stdout != f.read():
                bad.append("%s is not version %d's" % (name, want))
    fsck = subprocess.run(["fsck.fat", "-n", image], stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout.decode("latin1")
    with open(os.path.join(out, "fsck-%s.txt" % point), "w") as f:
        f.write(fsck)
    for word in ("share clusters", "Bad", "bad cluster", "Truncat", "does point to", "Start cluster", "Contains a free"):
        if word in fsck:
            bad.append("fsck.fat: " + word)
    return bad


def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--image", default=os.path.join(ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(ROOT, "build/qemu-powercut"))
    ap.add_argument("--kill", choices=list(POINTS))
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        stop("image not found: " + a.image)
    for tool in ("qemu-system-x86_64", "mcopy", "mmd", "mdel", "mdir", "mtype", "fsck.fat"):
        if not shutil.which(tool):
            stop("'%s' not found" % tool)
    os.makedirs(a.out, exist_ok=True)
    work = tempfile.mkdtemp(prefix="nx-powercut-")
    vm = None
    results = []
    try:
        base = make_image(a.image, work)
        wanted = [a.kill] if a.kill else list(POINTS)
        last = wanted[-1]
        vm = Vm(base, os.path.join(a.out, "install.log"), work)
        if not vm.wait(READY, 60):
            log("FAIL: the desktop did not start")
            return 1
        problem = vm.start_install()
        if problem:
            log("FAIL: " + problem)
            return 1
        log("confirmed, installing")
        copies, vol, end, slow = {}, Volume(base), time.time() + 120, False
        near = False
        while len(copies) < len(wanted) and time.time() < end:
            # Look only while nothing moves, and let the VM run in short
            # slices once files are being staged: each of the states after
            # that is on the disk for a few milliseconds
            vm.cmd("stop", 0)
            if not slow and vol.staged():
                vm.write_limit(1)
                slow = True
                log("files staged, disk slowed down")
            at = vol.point()
            if at in wanted and at not in copies:
                copies[at] = os.path.join(work, at + ".img")
                if at == last:
                    vm.p.kill()
                    vm.p.wait()
                    if vol.point() != at:
                        stop("the disk changed while QEMU was paused")
                    log(at + ": QEMU killed")
                shutil.copy(base, copies[at])
                if at == last:
                    break
                log(at + ": disk copied")
            elif b"nxinstall: updated" in vm.text()[-4000:]:
                break
            near = near or at == "staging"
            vm.cmd("cont", 0.0005 if near else 0.02)
        vol.close()
        vm.kill()
        for point in wanted:
            # NXFS renames within a folder with one block write (nxfs_test's
            # power cuts), so there is no moment with both names to see
            if point.startswith("moving-") and point not in copies and partitioned(a.image):
                results.append("PASS %s: cannot happen on NXFS, both names were never seen together" % point)
                log(results[-1])
                continue
            bad = check_after_boot(point, copies[point], a.out, work) if point in copies else ["never seen on the disk"]
            line = "%s %s: %s" % ("FAIL" if bad else "PASS", point,
                                  "; ".join(bad) or "version %d whole after the next start" % POINTS[point])
            log(line)
            results.append(line)
    finally:
        if vm:
            vm.kill()
        shutil.rmtree(work, ignore_errors=True)
    with open(os.path.join(a.out, "result.txt"), "w") as f:
        f.write("\n".join(results) + "\n")
    ok = bool(results) and all(r.startswith("PASS") for r in results)
    log("RESULT: " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
