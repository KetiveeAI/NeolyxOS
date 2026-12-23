#!/usr/bin/env python3
"""
NeolyxOS - the store's downloads on the running system (S7, RC1 item 21).

/apps/fetchtest starts /bin/store-fetch as the Store does; this script plays
the server over real TLS 1.3 with throwaway certificates. Four starts of a
VM, each checking results, the server's log and the files on the disk:

  downloads    key list, catalogue, icons, packages; connections cut twice, a
               server that ignores ranges, wrong bytes, a missing file, stop
               and go on
  power cut    QEMU is killed in the middle of a download
  after it     the download goes on from what the disk had, and is right
  stranger     a server whose certificate no root on the image signed: refused

Usage: scripts/qemu_store_test.py [--image FILE] [--out DIR]
  --image FILE  image from build_all.sh and rebuild_image.sh (never written)
  --out DIR     serial logs (default: build/qemu-store)
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
One VM at a time, 1 GB of memory, about two minutes. Needs the programs of
qemu_install_powercut_test.py, whose VM and disk code it uses, and openssl.

Copyright (c) 2025-2026 KetiveeAI
"""

import argparse
import hashlib
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_install_powercut_test as q  # noqa: E402
from store_test_server import StoreServer  # noqa: E402

MB = 1 << 20
DOWNLOADS = "::/Users/Shared/Downloads/"
bad = []


def check(ok, what):
    q.log(("ok    " if ok else "FAIL  ") + what)
    if not ok:
        bad.append(what)
    return ok


def put(image, path, data):
    q.run("mcopy", "-o", "-i", image, "-", path, input=data)


def get(image, path):
    r = subprocess.run(["mtype", "-i", image, path], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    return r.stdout if r.returncode == 0 else None


def open_file(path):
    with open(path, "rb") as f:
        return f.read()


def names(image):
    r = subprocess.run(["mdir", "-b", "-a", "-i", image, DOWNLOADS], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    return sorted(line.rsplit("/", 1)[-1] for line in r.stdout.decode().splitlines() if line.strip())


def make_pki(folder):
    q.run("bash", os.path.join(q.ROOT, "tests/userland/tlstest/gen_pki.sh"), folder)
    return folder


def trust(image, pki, port):
    """The image's address of the store, and one more root for its server"""
    with open(os.path.join(q.ROOT, "config/root-store/mozilla-roots.pem"), "rb") as f:
        roots = f.read()
    with open(os.path.join(pki, "root.pem"), "rb") as f:
        roots += b"\n" + f.read()
    put(image, "::/System/Library/Keys/roots/mozilla-roots.pem", roots)
    put(image, "::/System/Library/Store/source", b"https://10.0.2.2:%d\n" % port)


def skip_setup(image):
    subprocess.run(["mmd", "-i", image, "::/System/Config"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                   stdin=subprocess.DEVNULL)
    put(image, "::/System/Config/setup_complete.nlc", b"[setup]\n")


def start_program(vm, name):
    """Start /apps/<name> from the app drawer"""
    programs = [line.split()[3] for line in vm.text().decode("latin1").splitlines()
                if line.startswith("[DRAWER] Found program /apps/")]
    if "/apps/" + name not in programs:
        return False
    vm.key("meta_l", 2)
    vm.key("right")
    for _ in range(len(programs) + 2):
        vm.key("left", 0.05)
    for _ in range(programs.index("/apps/" + name)):
        vm.key("right", 0.05)
    vm.key("ret")
    return vm.wait(b"Launching /apps/" + name.encode(), 5)


def boot(image, out, name, work):
    vm = q.Vm(image, os.path.join(out, name + ".log"), work)
    ok = check(vm.wait(q.READY, 60), name + ": the desktop starts")
    return vm, ok and check(start_program(vm, "fetchtest"), name + ": fetchtest starts")


def lines(vm):
    for line in vm.text().decode("latin1").splitlines():
        if line.startswith(("[fetchtest]", "[store-fetch]")):
            q.log("      " + line)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-store"))
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    os.makedirs(a.out, exist_ok=True)
    work = tempfile.mkdtemp(prefix="nx-store-")
    vm = server = stranger = None
    try:
        rnd = random.Random(7)
        files, plan = {"/v1/keys.nxk": rnd.randbytes(700), "/v1/catalogue.nxc": rnd.randbytes(200000)}, []

        def add(kind, size, name=None):
            data = rnd.randbytes(size)
            h = hashlib.sha256(data).hexdigest()
            path = "/v1/p/%s.nxpkg" % h if name else "/v1/icons-%s.bin" % h
            files[path] = data
            return path, data, " ".join([kind, h, str(size)] + ([name] if name else []))

        icons = add("icons", 90001)
        cut = add("package", 5 * MB + 123, "Cut-1.0.0.nxpkg")
        whole = add("package", 700000, "Whole-1.0.0.nxpkg")
        wrong = add("package", 300000, "Wrong-1.0.0.nxpkg")
        once = add("package", 300000, "Once-1.0.0.nxpkg")
        gone = add("package", 1000, "Gone-1.0.0.nxpkg")
        stopped = add("package", 2 * MB, "Stopped-1.0.0.nxpkg")
        power = add("package", 3 * MB, "Power-1.0.0.nxpkg")
        del files[gone[0]]
        pki = make_pki(os.path.join(work, "pki"))
        server = StoreServer(pki, files)
        stranger = StoreServer(make_pki(os.path.join(work, "pki2")), files)
        server.faults = {
            cut[0]: [("cut", 1500000), ("cut", 1000000)],
            whole[0]: [("cut", 300000), ("whole",)],
            wrong[0]: [("flip", 10), ("flip", 299999)],
            once[0]: [("flip", 150000)],
            stopped[0]: [("slow", 600000)],
            power[0]: [("slow", 500000)],
        }
        image = os.path.join(work, "disk.img")
        shutil.copy(a.image, image)
        skip_setup(image)
        trust(image, pki, server.port)

        plan = ["ok keys", "ok catalogue", "ok " + icons[2], "ok " + cut[2], "ok " + whole[2], "damaged " + wrong[2],
                "ok " + once[2], "server " + gone[2], "stop " + stopped[2], "ok " + stopped[2], "ok " + cut[2]]
        put(image, "::/Users/Shared/fetchtest.txt", "\n".join(plan).encode() + b"\n")
        vm, ok = boot(image, a.out, "downloads", work)
        if ok:
            check(vm.wait(b"[fetchtest] RESULT: PASS", 150), "downloads: every line as planned")
        lines(vm)
        check(b"Wrong-1" not in vm.text() and b"Cut-1" not in vm.text(), "downloads: no app name in the serial log")
        vm.kill()
        check([r[1] for r in server.requests(cut[0])] == [None, 1500000, 2500000], "cut twice: goes on where it was, and is not fetched again later")
        check([r[1] for r in server.requests(whole[0])] == [None, 300000], "the ignored range")
        check(len(server.requests(wrong[0])) == 2 and len(server.requests(once[0])) == 2, "wrong bytes: one new try")
        again = server.requests(stopped[0])
        check(len(again) == 2 and again[1][1] and again[1][1] >= 256 * 1024, "stopped, then goes on: %s" % again)
        for item, name in ((cut, "Cut"), (whole, "Whole"), (once, "Once"), (stopped, "Stopped")):
            check(get(image, DOWNLOADS + name + "-1.0.0.nxpkg") == item[1], name + ": the file on the disk is right")
        check(get(image, DOWNLOADS + ".store-keys.nxk") == files["/v1/keys.nxk"] and
              get(image, DOWNLOADS + ".store-catalogue.nxc") == files["/v1/catalogue.nxc"], "the lists on the disk are right")
        check(not any("Wrong" in n or "Gone" in n or n.endswith(".part") for n in names(image)), "nothing else is there: %s" % names(image))

        put(image, "::/Users/Shared/fetchtest.txt", ("ok " + power[2]).encode() + b"\n")
        vm, ok = boot(image, a.out, "power cut", work)
        end = time.time() + 30
        while ok and time.time() < end and not (server.requests(power[0]) and server.requests(power[0])[0][3] > 1700000):
            time.sleep(0.05)
        vm.kill()
        check(bool(server.requests(power[0])), "power cut: QEMU killed during the download")
        part = [n for n in names(image) if n.endswith(".part")]
        q.log("      on the disk: %s" % [(n, len(get(image, DOWNLOADS + n) or b"")) for n in part])
        vm, ok = boot(image, a.out, "after it", work)
        if ok:
            check(vm.wait(b"[fetchtest] RESULT: PASS", 60), "after it: finished")
        lines(vm)
        vm.kill()
        q.log("      asked for: %s" % server.requests(power[0]))
        check(get(image, DOWNLOADS + "Power-1.0.0.nxpkg") == power[1], "after it: the file on the disk is right")
        fsck = subprocess.run(["fsck.fat", "-n", image], stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout.decode("latin1")
        with open(os.path.join(a.out, "fsck.txt"), "w") as f:
            f.write(fsck)
        check(not any(w in fsck for w in ("share clusters", "Truncat", "Contains a free")), "after it: fsck.fat finds no damaged file")

        put(image, "::/System/Library/Store/source", b"https://10.0.2.2:%d/\n" % stranger.port)
        put(image, "::/Users/Shared/fetchtest.txt", b"certificate keys\n")
        vm, ok = boot(image, a.out, "stranger", work)
        if ok:
            check(vm.wait(b"[fetchtest] RESULT: PASS", 30), "stranger: refused for its certificate")
        lines(vm)
        vm.kill()
        check(not stranger.log, "stranger: it was asked for nothing")
    finally:
        if vm:
            vm.kill()
        for s in (server, stranger):
            if s:
                s.close()
        shutil.rmtree(work, ignore_errors=True)
    q.log("RESULT: " + ("FAIL: " + "; ".join(bad) if bad else "PASS"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
