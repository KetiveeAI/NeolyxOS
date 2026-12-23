#!/usr/bin/env python3
"""
NeolyxOS - the Store as a user meets it, from the server to the installed app (S7,
RC1 item 21).

A normal image gets throwaway keys, and this script plays the store's server
over real TLS 1.3. Every step is done with mouse and keyboard and checked in
the serial log, in the server's log and on the disk:

  install   the Store starts, fetches and hands over the lists, an app is
            installed after the click in the desktop's dialog, its download
            is deleted
  update    a new catalogue offers 1.1.0; it replaces 1.0.0
  older     the Installer is asked to install 1.0.0 from a file: refused
  rollback  the server sends the first catalogue again: not accepted
  revoked   a new key list revokes the package key: a package signed with it
            is refused although the image trusts the key
  offline   without the server the saved list is shown; after another start
            the update is still installed and the revocation still counts

Usage: scripts/qemu_store_app_test.py [--image FILE] [--out DIR]
  --image FILE  image from build_all.sh and rebuild_image.sh (never written)
  --out DIR     serial logs and pictures (default: build/qemu-store-app)
Exit status: 0 when every check passed, 1 otherwise, 2 on bad usage.
One VM at a time, 1 GB of memory, about two minutes. Needs the programs of
qemu_install_powercut_test.py, whose VM code it uses, and openssl.

Copyright (c) 2025-2026 KetiveeAI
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
import qemu_store_test as s  # noqa: E402
from store_test_server import StoreServer  # noqa: E402

NXPKG = os.path.join(q.ROOT, "sdk/tools/nxpkg/nxpkg")
NXSTORE = os.path.join(q.ROOT, "sdk/tools/nxstore/nxstore")
# Screen positions at 1280x800. The Store's window is 900x600; its content
# starts at STORE. Rows are 68 high from 56 on; the button is 72 from the
# right edge. INSTALLER: the button of the first package.
STORE = (190, 100)
ROW_BUTTON, CHECK_BUTTON = (828, 90), (98, 572)
INSTALLER, DIALOG = q.INSTALLER_BUTTON, q.DIALOG_BUTTON
check = s.check


def make_app(work, name, version, icon):
    app = os.path.join(work, "src-%s-%s" % (name, version), name + ".app")
    os.makedirs(os.path.join(app, "bin"))
    os.makedirs(os.path.join(app, "resources"))
    shutil.copy(os.path.join(q.ROOT, "tests/userland/hello/hello"), os.path.join(app, "bin/app"))
    shutil.copy(os.path.join(q.ROOT, "System/Desktop/Icons", icon), os.path.join(app, "resources/app.nxi"))
    with open(os.path.join(app, "manifest.npa"), "w") as f:
        f.write('{"name":"%s","version":"%s","bundle_id":"org.neolyx.test.%s","category":"Utilities","binary":"bin/app",'
                '"icon":"resources/app.nxi","permissions":[]}\n' % (name, version, name.lower()))
    raw, out = os.path.join(work, "raw.nxpkg"), os.path.join(work, "%s-%s.nxpkg" % (name, version))
    q.run(NXPKG, "pack", app, "-o", raw)
    q.run(NXPKG, "sign", raw, "-k", os.path.join(work, "k/test-release.key"), "-o", out)
    os.unlink(raw)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=os.path.join(q.ROOT, "neolyx.img"))
    ap.add_argument("--out", default=os.path.join(q.ROOT, "build/qemu-store-app"))
    a = ap.parse_args()
    if not os.path.isfile(a.image):
        q.stop("image not found: " + a.image)
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    work = tempfile.mkdtemp(prefix="nx-storeapp-")
    vm = server = None
    try:
        q.run("make", "-s", "-f", os.path.join(q.ROOT, "sdk/package.mk"), "-C", os.path.join(q.ROOT, "sdk"), "nxpkg-tool", "nxstore-tool")
        if not os.path.exists(os.path.join(q.ROOT, "tests/userland/hello/hello")):
            q.run("make", "-s", "-C", os.path.join(q.ROOT, "tests/userland/hello"))
        web = os.path.join(work, "web")
        for d in ("k", "roots", "web/v1"):
            os.makedirs(os.path.join(work, d))
        for k in ("test-root", "test-catalogue", "test-release"):
            q.run(NXPKG, "keygen", k, cwd=os.path.join(work, "k"))
        shutil.copy(os.path.join(work, "k/test-root.pub"), os.path.join(work, "roots"))

        def keys(release):
            with open(os.path.join(work, "keys.txt"), "w") as f:
                f.write("catalogue active test-catalogue k/test-catalogue.pub\npackage %s test-release k/test-release.pub\n" % release)
            q.run(NXSTORE, "keys", os.path.join(work, "keys.txt"), "-k", os.path.join(work, "k/test-root.key"), "-o", web + "/v1/keys.nxk")

        def publish(*packages, oldest=None):
            with open(os.path.join(work, "store.txt"), "w") as f:
                for p, summary in packages:
                    f.write("app %s\ndeveloper NeolyxOS\nsummary %s\ndescription %s It prints a line and ends.\n" % (p, summary, summary))
                    f.write("min-version %s\n\n" % oldest if oldest and p == packages[0][0] else "\n")
            q.run(NXSTORE, "build", os.path.join(work, "store.txt"), "-k", os.path.join(work, "k/test-catalogue.key"),
                  "--roots", os.path.join(work, "roots"), "-o", web + "/v1")

        old, new = make_app(work, "Anna", "1.0.0", "app-clock.nxi"), make_app(work, "Anna", "1.1.0", "app-clock.nxi")
        other = make_app(work, "Bert", "2.0.0", "app-music.nxi")
        keys("active")
        publish((old, "A test app from the store."), (other, "Another test app."))
        first = {n: s.open_file(os.path.join(web, "v1", n)) for n in ("catalogue.nxc",)}

        pki = s.make_pki(os.path.join(work, "pki"))
        server = StoreServer(pki, folder=web)
        image = os.path.join(work, "disk.img")
        shutil.copy(a.image, image)
        s.skip_setup(image)
        s.trust(image, pki, server.port)
        s.put(image, "::/System/Library/Keys/store/test-root.pub", s.open_file(os.path.join(work, "k/test-root.pub")))
        s.put(image, "::/System/Library/Keys/packages/test-release.pub", s.open_file(os.path.join(work, "k/test-release.pub")))
        if b"NXPKG" in q.run("mdir", "-i", image, "::/Users/Shared").upper():
            q.run("mdel", "-i", image, "::/Users/Shared/*.nxpkg")
        s.put(image, "::/Users/Shared/Old.nxpkg", s.open_file(old))

        def shot(name):
            vm.cmd("screendump " + os.path.join(out, name + ".ppm"), 0.5)

        def seen(what, count, seconds):
            end = time.time() + seconds
            while time.time() < end:
                if vm.text().count(what) >= count:
                    return True
                time.sleep(0.1)
            return False

        def at(p):
            vm.click(STORE[0] + p[0], STORE[1] + p[1])

        def confirm(what, asks, name):
            """The desktop's dialog: is it there, then its right button"""
            if not check(seen(b"waiting for the user to confirm", asks, 60), what + ": the desktop asks"):
                return False
            time.sleep(1.5)
            shot(name)
            vm.click(*DIALOG)
            return True

        def installed():
            m = s.get(image, "::/Applications/Anna.app/manifest.npa") or b""
            return m.split(b'"version":"')[1].split(b'"')[0].decode() if b'"version":"' in m else None

        vm = q.Vm(image, os.path.join(out, "first.log"), work)
        if not check(vm.wait(q.READY, 60), "install: the desktop starts"):
            return 1
        check(not server.log, "install: nobody is asked before the Store is opened")
        check(s.start_program(vm, "Store"), "install: the Store starts")
        check(vm.wait(b"[Store] store-keys: accepted", 60) and vm.wait(b"[Store] store-catalogue: accepted", 60), "install: the desktop takes both lists")
        check(vm.wait(b"[store-fetch] icons: ", 30), "install: the icons are fetched")
        time.sleep(1.5)
        shot("1-list")
        checked = time.time()
        at(ROW_BUTTON)
        if confirm("install", 1, "2-dialog"):
            check(vm.wait(b"nxinstall: installed", 30), "install: installed")
            time.sleep(3)
            shot("3-installed")
            vm.key("ret", 0.5)                      # "App Installed", OK
            check(installed() == "1.0.0", "install: 1.0.0 is on the disk")
            check(not [n for n in s.names(image) if n.endswith(".nxpkg")], "install: the download is deleted")
        text = vm.text()
        for line in text.decode("latin1").splitlines():
            if line.startswith(("[Store]", "[store-fetch]", "[INSTALL]")):
                q.log("      " + line)
        check(not [line for line in text.splitlines() if line.startswith((b"[Store", b"[store-fetch")) and (b"Anna" in line or b"anna" in line)],
              "install: the Store writes no app name to the serial log")

        publish((new, "A test app from the store."), (other, "Another test app."))
        time.sleep(max(0, 11 - (time.time() - checked)))
        n = text.count(b"[Store] store-catalogue: accepted")
        at(CHECK_BUTTON)
        check(seen(b"[Store] store-catalogue: accepted", n + 1, 60), "update: the new catalogue is taken")
        checked = time.time()
        time.sleep(1.5)
        shot("4-update")
        at(ROW_BUTTON)
        if confirm("update", 2, "5-update-dialog"):
            check(vm.wait(b"nxinstall: updated", 30), "update: installed")
            time.sleep(3)
            check(installed() == "1.1.0", "update: 1.1.0 is on the disk")
            vm.key("ret", 0.5)

        # The installed version is withdrawn while the desktop runs
        publish((make_app(work, "Anna", "1.2.0", "app-clock.nxi"), "A test app from the store."), (other, "Another test app."), oldest="1.2.0")
        time.sleep(max(0, 11 - (time.time() - checked)))
        check(b"withdrawn by the store" not in vm.text(), "withdrawn: no warning before")
        at(CHECK_BUTTON)
        check(vm.wait(b"installed, but withdrawn by the store: ", 60), "withdrawn: the desktop warns when the new catalogue arrives")
        checked = time.time()
        time.sleep(1.5)
        shot("5b-withdrawn")
        check(installed() == "1.1.0", "withdrawn: nothing is removed")

        with open(web + "/v1/catalogue.nxc", "wb") as f:
            f.write(first["catalogue.nxc"])
        time.sleep(max(0, 11 - (time.time() - checked)))
        at(CHECK_BUTTON)
        check(seen(b"[Store] store-catalogue: refused", 1, 60), "rollback: the old catalogue is not taken")
        checked = time.time()
        time.sleep(1.5)
        shot("6-rollback")

        check(s.start_program(vm, "Installer") and vm.wait(b"[Installer] found Anna 1.0.0", 15), "older: the Installer lists the file")
        time.sleep(2)
        shot("7-installer")
        vm.click(*INSTALLER)
        time.sleep(3)
        shot("8-older")
        check(b"[Installer] asking the desktop to install" in vm.text(), "older: the desktop is asked")
        check(vm.text().count(b"nxinstall: installed") == 1 and vm.text().count(b"nxinstall: updated") == 1 and
              installed() == "1.1.0", "older: 1.1.0 stays")
        vm.kill()

        # Another start: the lists are there without the server; then the key is revoked
        s.put(image, "::/Users/Shared/Old.nxpkg", s.open_file(other))
        requests = len(server.log)
        keys("revoked")
        vm = q.Vm(image, os.path.join(out, "second.log"), work)
        check(vm.wait(q.READY, 60), "revoked: the desktop starts again")
        check(len(server.log) == requests, "revoked: a start of the system asks nobody")
        check(s.start_program(vm, "Store") and vm.wait(b"[Store] store-keys: accepted", 60), "revoked: the new key list is taken")
        check(vm.wait(b"[Store] store-catalogue: refused", 30), "revoked: the old catalogue is still refused")
        time.sleep(1.5)
        shot("9-revoked")
        check(s.start_program(vm, "Installer") and vm.wait(b"[Installer] found Bert 2.0.0", 15), "revoked: the Installer lists a new app")
        time.sleep(2)
        vm.click(*INSTALLER)
        time.sleep(3)
        shot("10-revoked-package")
        check(b"[Installer] asking the desktop to install" in vm.text() and b"nxinstall: installed" not in vm.text(), "revoked: it is refused")
        vm.kill()

        server.close()
        vm = q.Vm(image, os.path.join(out, "third.log"), work)
        check(vm.wait(q.READY, 60) and s.start_program(vm, "Store"), "offline: the Store starts")
        check(vm.wait(b"[store-fetch] keys: ", 90), "offline: it says so")
        time.sleep(1.5)
        shot("11-offline")
        vm.kill()
        check(installed() == "1.1.0", "offline: 1.1.0 is still installed")
        log = s.get(image, "::/Library/Logs/install.log") or b""
        with open(os.path.join(out, "install.log"), "wb") as f:
            f.write(log)
        check(b"older" in log or b"newer version" in log, "the install log says why 1.0.0 was refused")
        check(b"revoked" in log or b"withdrawn" in log or b"not trusted" in log, "the install log says why Bert was refused")
        fsck = subprocess.run(["fsck.fat", "-n", image], stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout.decode("latin1")
        check(not any(w in fsck for w in ("share clusters", "Truncat", "Contains a free")), "fsck.fat finds no damaged file")
    finally:
        if vm:
            vm.kill()
        if server:
            server.close()
        shutil.rmtree(work, ignore_errors=True)
    q.log("RESULT: " + ("FAIL: " + "; ".join(s.bad) if s.bad else "PASS"))
    return 1 if s.bad else 0


if __name__ == "__main__":
    sys.exit(main())
