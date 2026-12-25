# Proposal: getting the desktop back after it crashes or hangs

Status: **approved by the project owner on 2026-12-24, all nine decisions as
recommended, and implemented in seven steps.** The desktop is started again,
locked, at most 3 times in 5 minutes; then the stop screen offers R and Rescue.
A hang is only logged. "The problem today" describes the state before that, and
line numbers are of that time. A throwaway prototype
was built to test the approach and is not in the repository; "What the
prototype showed" lists its results.
Weak point 4 in `docs/security/weak-points-2026-11-30.md`, ops #184.
Checked against `main` at c9955f9 (2026-12-24).

It needed approval because it changes what the kernel does when a system
process ends, and because it decides who may sign in, or reach Rescue, after a
crash. It adds no syscall, and changes no public ABI, boot info, boot loader
or memory layout.

## Short version

- The desktop is one process that also is the window server, the lock screen,
  the message bus and the clipboard. When it ends today, nothing restarts it.
- Proposed: a small kernel thread starts it again from the copy of the desktop
  that the boot loader left in memory, after checking that copy.
- **The person is signed out and every app closes.** The new desktop shows the
  sign-in screen. Work an app did not save is lost.
- After 3 restarts in 5 minutes it stops trying and shows one line of text:
  restart the computer, or open NeolyxOS Rescue.
- A hang is only logged in the beta. No program is ended because it is slow.
- Recommended for the beta: the restart, the limit and the text screen.
  Keeping apps open across a restart is not.

## The problem today

Checked in QEMU with a test build of the desktop that writes to address 0 when
a key is pressed. The kernel is the one from `main`; Notes was open with text
in it.

- The kernel reported the page fault, ended the desktop (exit code 142),
  logged "Recovery requested for: desktop", and did nothing more.
- 12 seconds later the last picture was still on the screen, **with the text
  of the note readable**. Keys and mouse did nothing. The only way out is the
  power button.
- Notes was told that the window server was gone, saved its text and exited.
- With an endless loop instead of a crash, nothing was logged for 13 seconds
  and the picture stayed as it was.

By reading the code:

| Part | State |
| --- | --- |
| A fault in the desktop | The process ends (`kernel/src/arch/x86_64/isr_handler.c:346`). The fault router marks it "recovery requested" (`fault_router.c:178`), but nothing calls `svc_recovery_pending()` (`fault_router.c:317`). |
| `session_restart_desktop()` | No callers (`session_manager.c:328`). It would start `/System/NXRender/desktop` (`session_manager.c:39`), a file that is not on the image. |
| Watchdog | "desktop" is registered with 10 s (`main.c:404`), but nothing calls `watchdog_check()` or reports activity. **If it were only connected to the timer it would stop the whole computer:** it reports the fault with code segment 0 (`watchdog.c:161`), which the router takes for a kernel fault. |
| The desktop cannot start, or its main loop ends | It spins forever (`desktop/shell/main.c:28` and `:36`, `desktop_shell.c:4706`), so not even a process exit would be seen. |
| A fault in the kernel itself | Halts the machine. Not part of this proposal. |

## Design

### Who restarts it, and from what

A kernel thread, `desktopd`, created just after the desktop is started in
`kernel/src/core/main.c`. It holds a pointer to the desktop process. The code
that ends any process (`terminate()` in `process.c`) tells it when that
process ends, for whatever reason: a fault, an exit, or being ended.

It is in the kernel because the desktop is the first and only system process.
A supervisor in user space would need system rights of its own and would be a
second program that can crash. It draws no windows; its one line of text uses
the boot log code that the kernel already has.

It starts the desktop from the **boot image in memory**, the same bytes the
first start used. Three sources were compared:

| Source | For | Against |
| --- | --- | --- |
| **Copy in memory (recommended)** | Already reserved for the whole boot (`boot_image.c:56`), so it costs no memory. Needs no disk, so it works when the disk is the problem. Always matches the running kernel. | Memory damage could have changed it, so it has to be checked. |
| File on the disk | Fresh copy | Needs a working disk and file system at the worst moment; may be a newer version than the kernel after an update |
| A second, simpler desktop | Could survive a bug that hits the main one | A second lock screen and window server to write and keep secure. Rescue already does this job. |

### Is the copy intact?

At start-up the kernel computes the SHA-256 of the image, before any program
runs, and compares it before every restart. If it differs, the desktop is not
started and the stop screen appears.

This catches memory damage, by a kernel bug or a hardware fault. It does
**not** prove that the file on the disk was the right one, and does not stop
an attacker who already controls the kernel. That needs signing (weak point
13), which is separate. User programs cannot reach the image: its pages are
mapped for the kernel only.

### What happens, in order

1. The desktop ends. Its files, sockets, ports and shared memory are released
   by the existing process cleanup.
2. The screen is cleared at once and shows "The desktop stopped and is
   starting again. Apps are closing." Otherwise the last picture, which may
   hold personal content, would stay up with nobody signed in.
3. Apps get up to **3 seconds** to notice that the window server is gone, save
   and exit.
4. Every user process that is left is ended.
5. Keys and mouse movements from the gap are thrown away, until no key was
   pressed for 1 second (at most 3 seconds). Without this, what somebody typed
   into a document would land in the password field. It also leaves time to
   read the text.
6. The restart limit and the image are checked.
7. The desktop is started with the same arguments as at boot. It shows the
   sign-in screen, exactly as after switching the computer on.

## What the person loses

| | After a crash of the desktop |
| --- | --- |
| Signed-in session | Ended. The password is needed again. |
| App windows | All close. Apps in their own process (Notes, Files, Settings, Task Manager, Store) receive "disconnected" and get the 3 seconds. The window protocol has no way to reconnect. |
| Unsaved work | **Lost, unless the app saves by itself.** Notes saves 1.5 s after the last change and again when it is disconnected. An app that ignores the disconnect, or needs more than 3 seconds, loses what it had not saved. |
| Terminal, Font Manager and other views inside the desktop | Gone at once, with no time to save. Commands started in Terminal are ended. |
| Clipboard | Emptied; it lives in the desktop. |
| NXBus connections, notifications | Gone; the broker is in the desktop. They start again empty. |
| Shared memory | Released with the processes that used it. Nothing leaks into the next session. |
| Input focus, window positions | Not kept. |
| App being installed or removed | Stopped. When the desktop starts, `app_install_recover()` puts back the old version or finishes the new one, as after a power cut. The install has to be started again. |
| Download in the Store | Stopped; has to be started again. |
| Files already saved, settings | Kept. Settings are written to a new file and then renamed. |
| Waiting time after wrong passwords | Starts again at zero, as after a restart of the computer today. |

The rule for texts and release notes: say "apps close and unsaved work is
lost". Never say "your session is restored".

## Security

- **Locked, always.** The lock screen is set up before the window server
  (`desktop_shell.c:4397`), and no argument or stored state can say "already
  signed in". The supervisor cannot pass one, because none exists. A computer
  without an account opens without a password, as it does at boot.
- **Nobody can take the desktop's place in the gap.** Only the supervisor
  starts a process with system rights; `spawn` never passes them on
  (`syscall.c:319`). Ports named `nx.*` are refused to anyone else
  (`nx_chan.c:530`), and so are the screen and input calls. An app cannot show
  a false password screen.
- **Nothing survives into the next session.** All user processes end before
  the new desktop starts. This matters: the new desktop does not know the old
  apps, and an app with the right to end processes could otherwise go on
  running behind the sign-in screen.
- **Crashing the desktop on purpose gains nothing.** It leads to the sign-in
  screen or, after four times, to the stop screen. It does clear the waiting
  time after wrong passwords. Pressing the power button does that too, and the
  limit allows it three times in five minutes.
- **Rescue does not become easier to reach.** The stop screen offers what F2
  offers at start-up without a password. Rescue started from there applies the
  same rule that hides `/Users` and `/home` from programs, after every app has
  ended. Rescue also has "Erase and Start Over", which F2 reaches today as well.
  If Rescue gets a password later (`boot-menu-password.md`, steps 2 and
  3), the stop screen must follow the same rule; until then, removing the
  choice there would protect nothing.
- **Process number 1.** `nx_procinfo.c:255` protects "PID 1 or lower" as well
  as system processes. After a restart the desktop has another number, and an
  ordinary app could get number 1 and could not be ended. The check must use
  the system flag alone.

## When it keeps crashing

Three restarts are allowed in five minutes. At the fourth crash this stays on
the screen:

> The desktop keeps stopping. Press R to restart, or S for NeolyxOS Rescue.

- It is drawn with the kernel's existing text screen: no window, no pointer,
  no log lines or file names, because the person may not be signed in.
- **R** writes the disks out and restarts. The computer never restarts by
  itself, which is the present policy (`reboot_guard.c`).
- **S** opens Rescue without a restart. The rule that hides personal files is
  set and checked first, and there is no way back to the normal desktop without
  a restart. Rescue gets its own three restarts. After a crash, Rescue does not
  reopen the browser by itself.
- **Only R is offered** when it is Rescue that keeps crashing; when an app could
  not be ended, because it may hold personal files; and when the image has
  changed or the start fails, because Rescue is started from the same image.
- Somebody may be typing when the desktop crashes, and an "r" in a document
  must not restart the computer. So keys only count once no key was pressed
  for 1 second, or 3 seconds after the text appeared.
- If the disks cannot be written out, the text says so and asks for R again.
- With the virtio display (the default in the virtual machine) the text has to
  be copied to that display as well, or nobody sees it.

## Hangs

The desktop asks for input on every turn of its main loop, normally at least
every 16 ms. The kernel can note the time of the last call, with no new
syscall. A long gap is a sign of a hang, **but not proof**: installing an app
runs inside the same loop, and nothing asks for input until it is done.
In the test an app of 3 MB took 2.6 seconds without a single input call. On a
slower computer or with a much larger app it can pass 10 seconds.

| Option | Result |
| --- | --- |
| A. Do nothing | A hung desktop needs the power button. Nothing is known afterwards. |
| **B. Write a log line after 10 s without input calls, and another when it answers again (recommended for the beta)** | Never ends a slow desktop. Gives real numbers for C and D. |
| C. As B, and a key combination that ends the desktop, working only while it has not answered for 10 s | The person decides. An accidental press during a long install loses work. |
| D. End it automatically after a time limit | Would end slow but healthy desktops. Not before long work has moved out of the main loop. |

The kernel cannot interrupt itself, so none of these help if the desktop hangs
inside a kernel call. A long call that does return is logged afterwards.

The log cannot tell an endless loop from slow work until the second line comes.
CPU time does not help: in a test an install on a very slow disk used as much of
it as an endless loop, because the kernel waits for the disk by polling.

The spin loops in `main.c` and `desktop_shell.c` should become a plain exit, so that a
desktop that cannot start is treated as a crash.

The existing watchdog is not connected and no longer lists the desktop; see "The
problem today" and the warning in `watchdog.c`.

## What is logged

One line each on the serial log and in the boot log in memory: the reason
(exit code; the fault report already gives the exception and address), apps
still running after the 3 seconds, the result of the image check, "restart n
of 3", the new process number and the time it took, the stop screen, the key
chosen there, and long gaps without input calls. No window titles, file names,
typed text or account names.

Saving these lines to the disk would help with bug reports, but writes to the
disk right after a crash. Recommended: only on serial and in memory for the
beta.

## What the prototype showed

The prototype was about 180 lines in the kernel plus a few hooks, run in QEMU with KVM, 1 GB and
one processor. Times will be longer on slower computers.

| Tested | Result |
| --- | --- |
| Crash while signed in, Notes open with unsaved text | Notes saved and exited by itself. The new desktop process existed 75 ms after the crash and first asked for input 86 ms later. |
| Is it locked? | Sign-in screen every time. The Meta key, Ctrl+Shift+Esc and Esc started nothing; a wrong password was refused, the right one worked. The note was there. |
| Checking the image (5 MB, SHA-256) | 15 to 16 ms |
| Four crashes in a row, the last two on the sign-in screen | Three restarts, then the stop screen |
| S on the stop screen | Rescue opened, with the rule that hides personal files. After a crash, Rescue came back as Rescue. |
| R on the stop screen | The computer restarted. The prototype did not write the disks out first; the real one must. |
| Endless loop | Logged after 10 s. The healthy desktop was never reported, also not during the install. A test key then ended it, and it came back locked. |
| The desktop exits by itself | Same as a crash |
| Virtio display | Restart and stop screen both visible, after copying the text to that display |

**Not tested:** the text shown during the gap (it was gone before a screenshot
could catch it), keys typed during the gap, an app that does not exit within 3
seconds, an image that has changed, a crash in the middle of an install, memory
leaks over several restarts, two processors, and real hardware. The tests in
"Steps" have to cover the first six.

## Steps

Each is its own pull request and leaves `main` working.

| | Change | Checked by |
| --- | --- | --- |
| 1 | The desktop exits instead of spinning when it cannot start. "Protected" means the system flag, not PID 1 (`nx_procinfo.c:255`, `kernel/src/security/task_port_protection.c:367`, and the scripts that look for PID 1: `qemu_run.sh`, `qemu_settings_test.sh`). | Existing tests |
| 2 | The restart limit as a small function without hardware access. SHA-256 of the image at start-up. | Host test: 3 allowed, 4th refused, window passes, clock at 0 |
| 3 | `desktopd` with the text screen and **R** only: a crash is seen, the screen is cleared, apps end. No restart yet. | VM test: crash, text on both display types, R restarts |
| 4 | The restart itself, with drained input. | VM test below |
| 5 | **S** for Rescue in place. | VM test: `/Users` hidden; when Rescue keeps crashing, only R is offered |
| 6 | Log lines for hangs. | VM test: endless loop is logged, long install is not ended |
| 7 | Remove `session_restart_desktop`, the unused recovery flag and the desktop's watchdog entry. Update weak point 4, `docs/STATUS.md` and the known limits in `docs/beta/rc1-checklist.md`. | Build, full test run |

Steps 1 to 4 are the part that matters. If time runs short, 5 and 6 can wait:
the stop screen then offers R, and Rescue is reached with F2.

### The test that crashes the desktop

`scripts/qemu_desktop_crash_test.py`, with a desktop built with
`-DDESKTOP_CRASH_TEST=1`. That build has three keys: write to address 0,
endless loop, and exit. A check in the release build fails if the switch is on
in an image we publish. The test signs in, types into Notes, crashes the
desktop and checks:

- the old picture is gone and the text is shown (with an app that takes the
  full 3 seconds, so that there is time for a screenshot);
- the sign-in screen appears, keys open nothing, a wrong password is refused;
- keys pressed in the gap are not in the password field;
- a changed image is refused, and free memory is the same after each restart;
- a crash during an install leaves the old or the new app, never half of one;
- after signing in, the note is there and no old process is left;
- the fourth crash gives the stop screen, and R and S work;
- all of this on both display types.

## Risks

| Risk | Answer |
| --- | --- |
| The process cleanup has never been used on the desktop; something may leak or stay locked | It is the same code every app uses. The test compares free memory after each of the three restarts. |
| Damage that caused the crash is in the kernel, and the new desktop runs on it | Possible. The limit bounds it, and the stop screen asks for a real restart. |
| An app is writing a file when it is ended after 3 seconds | The kernel does not stop a process in the middle of a file call, but a file made of several writes can be half done. Same as ending the app in Task Manager. |
| A crash at the same place every time, for example a damaged settings file | The limit, then Rescue |
| Crashes become less visible and are not reported | The text on the screen says so, and every restart is logged |
| Late change to the kernel before the freeze | Small steps; step 4 can be left out and step 3 still improves on today |

## For the public beta?

**Yes for steps 1 to 5, if they are merged by about 2027-01-20**, which leaves
time to test before the freeze on 2027-01-31. Today a single bug in any part of
the desktop leaves the person with a dead screen and nothing to press. The
change is small, needs no ABI, and each step can be taken back alone. Step 6 is
useful during the beta and low risk.

If step 4 is not solid by then, ship step 3: a clear text and R.

After the beta: windows that survive a restart, ending a hung desktop
automatically, moving installs out of the main loop, and separating the lock
screen and window server from the rest of the desktop.

## Decisions for the owner

All nine were approved as recommended on 2026-12-24.

1. **Should the kernel restart the desktop at all?** Recommended: yes, with a
   kernel thread as described.
2. **From which copy?** Recommended: the one in memory, checked with SHA-256.
3. **May all apps be closed, with up to 3 seconds to save?** Recommended: yes.
   Keeping them open needs a new version of the window protocol.
4. **Always back to the sign-in screen?** Recommended: yes, with no exception.
5. **The limit.** Recommended: 3 restarts in 5 minutes, then the stop screen,
   and never an automatic restart of the computer.
6. **Rescue on the stop screen without a password?** Recommended: yes, as with
   F2 today, and with whatever rule F2 gets later.
7. **Hangs in the beta.** Recommended: B, log only. C can be added later
   without changing anything else.
8. **Save the crash lines to the disk?** Recommended: not in the beta.
9. **In the beta?** Recommended: steps 1 to 6 before the freeze, with step 3
   alone as the fallback. Step 7 whenever it fits.
