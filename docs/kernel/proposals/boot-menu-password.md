# Proposal: nothing behind the boot menu without the password

Status: **plan, waiting for the project owner's decisions (last section).
Nothing here is implemented.** The owner asked for a plan on 2026-12-23,
after NeolyxOS Rescue (PR #133). Audited against `main` at 7bb0d27.

## The problem

Sign-in and the lock screen check the account password
(`docs/desktop/lock-screen.md`). The F2 boot menu of an installed system asks
for nothing, and some of its entries reach the same files.

| Entry | Without a password today |
| --- | --- |
| **Terminal** | Runs inside the kernel, before System Integrity Protection is on. It reads, creates and deletes **any** file, `/System/Security` with the account store included. Checked in QEMU with a test file there: shown, removed, and a new one created. So whoever can press F2 can read every personal file and get past the sign-in. |
| Nucleus Disk | Formats and changes partitions. |
| Install NeolyxOS | Erases a disk and installs. |
| NeolyxOS Rescue, Zepra (PR #133) | The Rescue screen shows no personal files, but a program running in it can read `/Users`, like any program. |
| Boot Options | Only stored; no option changes anything yet. |
| The others | Start, restart, texts. |

Until PR #132 the menu lost most key presses, which hid this. It works now,
so the Terminal has to be dealt with before the public beta.

## What a password can and cannot do

The disk is not encrypted. Somebody who starts the computer from a USB stick,
or takes the disk out, reads everything whatever the menu asks. This plan
stops a person who sits down at the computer and presses keys. Only disk
encryption (step 3) stops the rest, and the user interface must not claim
otherwise.

## Step 1: take away what goes around the password (before the beta)

No password prompt is needed for this, because nothing that needs one stays.

1. **Remove Terminal from the boot menu.** The desktop's Terminal runs
   `/bin/nxsh` as an ordinary process under System Integrity Protection. The
   kernel's one stays available in a developer build
   (`KCFLAGS=-DBOOT_MENU_TERMINAL=1`), off in every image we publish.
2. **Remove Nucleus Disk from the boot menu.** If the account store and
   `/Users` are on different partitions, formatting one opens the other. It
   returns in step 2.
3. **Hide personal files from programs in Rescue.** The kernel knows it is
   starting Rescue (`boot_desktop_set_start`). For that start it adds one rule
   to System Integrity Protection: ordinary processes may not read, list or
   change `/Users` and `/home`. The mechanism exists (`SIP_PROT_SECRET`, used
   for `/System/Security`). Zepra in Rescue keeps its temporary profile in
   `/tmp` or in memory.
4. **Install stays, without a password,** as long as it erases the whole disk
   it is pointed at. It destroys data but shows none, a USB stick can do the
   same, and it is the only way out for somebody who forgot the password. It
   must say so and ask for a typed confirmation.
5. **Future boot options keep the sign-in.** Safe mode or single user, once
   they do something, still start with the password.

No syscall, boot info or UEFI loader change. The menu loses two entries.

## Step 2: tools in Rescue, after signing in

Tools that show or change data come back as ordinary programs in NeolyxOS
Rescue, behind the account password:

| Rescue, before signing in | After signing in |
| --- | --- |
| Zepra Browser, Restart, Shut Down | Start-up Log, Terminal (`/bin/nxsh`), a disk tool, copying files out |

- **The existing lock screen asks**, in the desktop process
  (`lock_flow.c`, `nxaccount.c`): the same rules, waits after wrong passwords
  and backup copy, tested already. No password code or drawing goes into the
  kernel, and there is no second password to forget.
- The browser stays outside: help has to be reachable for somebody who cannot
  sign in.
- If the account store is unusable, the tools stay locked, as on the lock
  screen. The browser and Install remain.
- After signing in, the Terminal and copying need `/Users`. The rule of step 1
  then has to be lifted for the programs Rescue starts. That is a new
  permission from the desktop to the kernel, so it needs its own `[ABI]`
  proposal; a per-start grant like Task Manager's
  (`NX_SPAWN_GRANT_PROC_ADMIN`) fits.
- Wrong-password waits are kept in memory, so a restart clears them, as on
  the lock screen today.

## Step 3: disk encryption (after the beta)

The part that protects a lost or stolen computer. It needs its own proposal:
where the key comes from (password, TPM), what the loader must decrypt, a
recovery key, and moving existing disks. Steps 1 and 2 stay useful with it.

## Tests

- `scripts/qemu_rescue_test.py`: the menu has no Terminal and no Nucleus Disk;
  a program started in Rescue cannot open, list or write under `/Users`, and
  the same program can after a normal start; Zepra's stand-in still runs.
- `tests/host/sip_test.c`: the Rescue rule, for ordinary and system processes.
- Installer: no personal file survives an installation without a password.
- Step 2: right, wrong and too many passwords in Rescue; a damaged account
  file; no tool runs, and no log is shown, before signing in.

## Also to check in step 1

- The keyboard shell the kernel falls back to when the desktop cannot start
  (`kernel/src/core/main.c`, `exec <file>`) is another way in without a
  password. It should offer restart and the log only.
- `kernel/src/core/recovery.c` is compiled but never called. Remove it, so no
  one wires it up without these rules.

## Decisions for the owner

1. **Do step 1 before the public beta?** Recommended: yes. The Terminal entry
   makes the sign-in useless for anybody at the keyboard.
2. **May Install erase the computer without the password?** Recommended: yes,
   with a typed confirmation, or a forgotten password makes the computer
   unusable without a USB stick.
3. **May Zepra open in Rescue without the password?** Recommended: yes, once
   step 1 hides `/Users` from it.
