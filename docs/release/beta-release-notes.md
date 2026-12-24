# NeolyxOS public beta: release notes (DRAFT)

> Draft for the owner, not published. Written against `main` at 90fd9c2 on
> 2026-12-24. Before a release: fill in the fields in angle brackets, check
> section "Known limits" against the release commit, remove this box.

**Version:** <tag> · **Date:** <date> · **Commit:** <commit>
**File:** `<neolyxos-LABEL.img>` · **SHA-256:** `<from the build record>`

NeolyxOS is an operating system with its own kernel, boot loader, file handling,
window system and apps. It is not based on Linux. This is the first public beta,
for trying it out **in a virtual machine**. Do not keep anything in it that you
can't lose.

## What you need

- A PC with a 64-bit Intel or AMD processor that can run QEMU, with UEFI
  firmware for it (OVMF). All tests ran in QEMU with KVM on Linux. Other
  virtual machine programs, Windows and Mac hosts were not tried.
- 1 GB of memory for the virtual machine; 2 GB is comfortable.

## Start it

Check the download first, then work on a copy, because the system saves your
files into the image:

```bash
sha256sum --check <neolyxos-LABEL.img>.sha256
```

```bash
cp <neolyxos-LABEL.img> my-neolyxos.img
```

```bash
qemu-system-x86_64 -enable-kvm -cpu host -m 2G -smp 2 \
  -bios /usr/share/ovmf/OVMF.fd -machine pc,usb=off \
  -device ahci,id=ahci0 -drive file=my-neolyxos.img,format=raw,if=none,id=boot \
  -device ide-hd,drive=boot,bus=ahci0.0 \
  -netdev user,id=net0 -device e1000,netdev=net0
```

The OVMF file may be in another place on your computer. Setup asks for a name
and a password. **There is no way to recover a forgotten password.**

## What is in it

- Desktop with dock, app drawer, search, window tiling, lock screen and sign-in.
- Files, Notes (also the text editor), Terminal with a shell and file commands,
  Calculator, Task Manager and System Settings.
- Network over a wired connection, and HTTPS (TLS 1.3) with Mozilla's list of
  root certificates.
- Signed app packages: install with the Installer, remove from the app drawer.
  An install that is cut off by a power failure leaves the old version or the
  new one.
- Store: <open at ADDRESS / the app is there and says "The store is not open yet">.
- A boot menu (press F2 at start) with **NeolyxOS Rescue**: the log of the last
  start, and **Erase and Start Over**. Options > **Install NeolyxOS** installs it
  to a second, empty disk.

Apps run in separate processes. They can't read the screen, see keys typed in
other windows, or change system files.

## Known limits

**Where it runs**

- Virtual machines only. It has not been verified on real hardware.
- Installing works only to a second SATA (AHCI) disk of the virtual machine, of
  at least 16 GB, and erases that whole disk. No USB or NVMe disks, no
  encryption, no installing beside another system. The disk image you downloaded
  is also the install disk.
- No USB keyboard, mouse or storage. QEMU's standard PS/2 keyboard and mouse work.
- Secure Boot must be off: the loader is not signed.
- One processor is used, whatever the machine has.
- With several busy programs, one may get more or less processor time than it
  should.
- At most 64 GB of memory is used; tested with up to 8 GB.
- The disk image is 64 MB, with about 30 MB free for your files and apps. An
  installed system has the whole disk.

**Your account and files**

- One account. Its password can't be changed.
- A forgotten password can't be reset. The way out is Erase and Start Over,
  which deletes every personal file.
- Anyone who can press F2 can erase the system this way, without the password.
  They can't read your files with it.
- The disk is not encrypted. Anyone with the image file can read your files.
- Every app can read almost every file on the disk, and can change or delete
  your personal files. The password file and the system are protected.
- End Task in Task Manager loses unsaved work.

**Safety**

- The memory protections of current systems are missing: data can be run as
  code (no NX), no SMEP or SMAP, no address randomisation. Do not open files or
  run programs you don't trust.
- If the desktop crashes, it starts again and you sign in again. All apps close,
  and what they did not save is lost. If it hangs, you have to restart the
  virtual machine.
- HTTPS does not check whether a certificate was revoked.
- No automatic updates. A new version is a new image, and your files stay in
  the old one.

**Missing or rough**

- No sound for apps, no IPv6, no TLS 1.2 (some websites will not connect).
- No web browser is included; Rescue shows its entry as not available.
- Setup says "Not connected" on wired networks, also when the network works.
- Files opens the folder with all users first, not your own folder.
- The Store has no Open button: start a new app from the app drawer.
- The app drawer also lists small test programs (`memstress`, `cpuhog`, ...).
  They are for our tests, and some use up all memory or processor time on
  purpose.

## Reporting a problem

Use the bug report form: <https://github.com/KetiveeAI/NeolyxOS/issues/new/choose>.
Give the version above, how the virtual machine was started, and what you did.
A screenshot helps. The log of the last start is under F2 > NeolyxOS Rescue >
Start-up Log. **Security problems:** please don't open a public issue; see
`SECURITY.md`.

Licence: <see `LICENSE`; the owner has to settle checklist item 17 first>.
