# Proposal: nothing behind the boot menu without the password

Status: **step 1 is implemented** (approved by the project owner on
2026-12-23, see the last section); steps 2 and 3 are plans. Step 1 differs
from the first plan in one point, Install: see "The installer" below.

## The problem

Sign-in and the lock screen check the account password
(`docs/desktop/lock-screen.md`). The F2 boot menu of an installed system asks
for nothing, and some of its entries reach the same files.

| Entry | Without a password before step 1 |
| --- | --- |
| **Terminal** | Runs inside the kernel, before System Integrity Protection is on. It reads, creates and deletes **any** file, `/System/Security` with the account store included. Checked in QEMU with a test file there: shown, removed, and a new one created. So whoever can press F2 can read every personal file and get past the sign-in. |
| Nucleus Disk | Formats and changes partitions. |
| Install NeolyxOS | Erases a disk and installs. |
| NeolyxOS Rescue, Zepra (PR #133) | The Rescue screen shows no personal files, but a program running in it can read `/Users`, like any program. |
| Boot Options | Only stored; no option changes anything yet. (Removed with the new boot menu; "Show messages while starting" works.) |
| The others | Start, restart, texts. |

Until PR #132 the menu lost most key presses, which hid this.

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
   (`KCFLAGS=-DBOOT_MENU_TOOLS=1`, with the disk tool), off in every image we publish.
2. **Remove Nucleus Disk from the boot menu.** If the account store and
   `/Users` are on different partitions, formatting one opens the other. It
   returns in step 2.
3. **Hide personal files from programs in Rescue.** The kernel knows it is
   starting Rescue (`boot_desktop_set_start`). For that start it adds one rule
   to System Integrity Protection: ordinary processes may not read, list or
   change `/Users` and `/home`. The mechanism exists (`SIP_PROT_SECRET`, used
   for `/System/Security`). Zepra in Rescue keeps its temporary profile in
   `/tmp` or in memory.
4. **Install stays in the menu without a password, but does nothing yet.**
   See "The installer".
5. **Future boot options keep the sign-in.** Safe mode or single user, once
   they do something, still start with the password.

No syscall, boot info or UEFI loader change. The menu loses two entries.

Done with it: the keyboard shell the kernel falls back to without a desktop
no longer starts programs, and the unused `recovery.c` is gone. In Rescue the
protection also stays on when failed starts have put `boot_guard` into its
recovery mode, which turns it off otherwise.

### The installer

The plan was to keep Install as the way out for a forgotten password, behind a
typed confirmation. Testing it showed that it cannot be that yet:

- It partitions and formats the chosen disk, but copies NeolyxOS to the disk
  the system is running from. The chosen disk ends up empty, and the screen
  says "Your system is ready".
- On a disk that held NeolyxOS before, it left the old root folder and most of
  the file table in place, so old files could have shown up again. Fixed.
- It lost key presses, like the menu. Fixed.

So the menu entry now says that installing isn't available yet and changes
nothing. Behind a build switch (`INSTALLER_WRITES_TARGET`,
`kernel/include/core/installer.h`) it has the typed `ERASE`, refuses the disk
the system runs from, and restarts afterwards. What is missing is copying the
system to the chosen disk and starting from it. **Until then nobody who
forgets the password can get the computer back without a new disk image.**

**Since 2026-12-24** the installer copies the system and checks every file
(`installer.md`, part B); the menu offers it again, under Options.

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

- `scripts/qemu_boot_menu_test.py`: the menu has neither tool; the program
  `personaltest` gets at nothing under `/Users` in Rescue and at everything
  after a normal start; Install changes no disk until ERASE was typed. The installer itself is
  tested by `scripts/qemu_install_test.py` and `tests/host/install_core_test.c`.
- `tests/host/sip_test.c`: the Rescue rule, also after failed starts.
  `tests/host/install_confirm_test.c`: the typed word.
- Step 2: right, wrong and too many passwords in Rescue; a damaged account
  file; no tool runs, and no log is shown, before signing in.

## Decisions of the owner (2026-12-23: yes to all three)

1. Step 1 is done before the public beta.
2. Install may erase the computer without the password, after a typed
   confirmation. (On hold: it has to install something first.)
3. Zepra may open in Rescue without the password, with `/Users` hidden from it.
