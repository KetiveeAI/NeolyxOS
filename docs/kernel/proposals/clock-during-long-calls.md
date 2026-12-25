# Proposal: a clock that keeps running during long system calls

Status: **approved by the owner on 2026-12-25, all three questions of section 8
as recommended. Steps 1 and 2 of section 7 are built (section 9).** "Today" in
sections 1 to 6 means before that.
Ops tasks: #783 (this) and #726 (same cause, open; see section 5).
Checked against `main` at 6fdce02 (PR #169), 2026-12-25.

## 1. The problem

`pit_get_ticks()` counts timer interrupts, one per millisecond. System calls
run with interrupts off (`syscall_msr_init` in `arch.S`), and disk drivers wait
by polling. So during a disk write the count stands still, and the interrupt
controller remembers only one missed tick.

**Recommendation: calculate the time from the CPU's cycle counter instead of
counting interrupts (option A, section 6).** A prototype removed the lag in
every test and turned a freeze of 2 min 24 s on a drive that does not answer into 5 seconds.
Nothing found here loses data or opens the lock screen early, so it does not
have to stop the beta.

## 2. Measurements

QEMU, 1 GB, AHCI disk with the FAT image. A test build printed the tick next to
the cycle counter and the computer's own clock (CMOS). The load is one app
update from the Installer. "Slow disk" is 16 s at 1 write a second, then
20 a second. One run per row.

| Machine | Disk | Longest system call | Tick behind, during | Tick behind, afterwards |
|---|---|---|---|---|
| KVM, as QEMU sets it up | slow | 18.7 s (`write`) | 16.7 s | 0, caught up about 1 to 7 s later |
| KVM, missed ticks not repeated | slow | 18.7 s (`write`) | 20.3 s | **20.3 s, for good** |
| KVM, missed ticks not repeated | full speed | under 0.1 s | 0.14 s | 0.14 s, of which 0.11 s from before the update |
| QEMU without KVM | 20 writes a second | 5.4 s (`write`) | 13.1 s | **13.1 s, not caught up 3 s later** |

- KVM repeats missed ticks (`kvm-pit.lost_tick_policy=delay`), which hides the
  problem in our tests. `discard` turns that off. It is the closest we can get
  to real hardware here; **real hardware was not tested**.
- QEMU without KVM, which `scripts/qemu_run.sh` uses when `/dev/kvm` is
  missing, loses ticks too. VirtualBox, VMware and Hyper-V were not tested.
- In the second row `rtc.unix` was 21 s behind the CMOS clock at the end.
- At full speed the loss is small. It takes a slow or failing disk, or a busy
  host, to lose seconds.

**A drive that does not answer.** The AHCI limit is 5 s by the tick, or
20 million polls when the tick stands still. The comment in `ahci_cmd.h`
expects 2 to 20 s for those polls. One `write` system call was made to wait for
a command that never ends (KVM):

| Kernel | The computer stands still for |
|---|---|
| Today | 144 s (2 min 24 s) in KVM, where each poll is slow |
| Prototype of option A | 5.0 s, then the port is reset and the update completes |

## 3. What uses the tick, and does it matter

"Lost" means ticks that never come back. "Jump" means they come back all at
once, as in KVM today and with option A.

| User | Effect | Matters? |
|---|---|---|
| AHCI time limits (`ahci.c`) | Never expire inside a system call; only the poll limit ends the wait | **Yes.** The whole computer stands still, see above |
| `rtc.unix` (132): `time()` in nxlibc, certificate dates in nxhttp, expiry of store keys and catalogue | Start time plus ticks: slow by everything lost since start | **Yes, slightly.** Seconds, against limits of days. It adds up until the next restart |
| Clock in the menu bar | Reads the CMOS clock again every second (`rtc.get`) | No. It stands still during the call and is then right |
| Auto-lock (`desktop_lock_service`) | Lost: locks later by the lost time. Jump: right | Slightly. 20 s on a setting of 1 to 60 minutes, on the unsafe side |
| Waiting time after wrong passwords (`lock_flow.c`) | Lost: a longer wait. Never shorter | No, safe side |
| CPU time per process, idle time (`total_time`, Task Manager) | Lost: time is missing. Repeated ticks go to whichever process runs then | **Yes, for Task Manager** (#726). Option A alone does not fix it |
| `sleep`, `obj.wait` and stream waits (`process.c`, `nx_chan.c`, `nx_stream.c`) | Lost: wake up late by the lost time. Jump: all that are due wake at once | Slightly. Nothing else runs during the call anyway |
| `time` (3): desktop timers, animations, double click, notices, Notes autosave (1.5 s), nxwindow (2 s) and nxbus (1 s) reply limits | Lost: they last longer. Jump: may expire at once | Slightly. The reply loop in `nxwindow.c` reads waiting messages before it looks at the time |
| End after "please exit" (`term_deadline`), 3 s for apps after a desktop crash | Lost: a later end | No |
| TCP repeats, connect, send and receive limits, DNS, ARP | Lost: later. Jump: one early repeat is possible | Slightly. `netd` and the waiting loops take in packets before they check limits. The larger loss is that nothing is received during the call |
| DHCP lease (`network.c`) | Lost: renewed later | Only if hours are lost: half of the lease is left as reserve |
| Desktop hang log (PR #170), turns of 10 ms (`sq_slice_charge`), virtio-gpu waits | Use the cycle counter already | No |
| Memory reclaim interval (2 s), log and refusal limits, new random seed, firewall and IDS windows, restart limit after crashes | Windows last longer | No |
| Times in audit, SIP, IDS and session records | Slow by the lost time | Slightly: they do not match the wall clock |
| `nxdisplay_kdrv_wait_vsync`, `pit_sleep_ms` | Would **never return** inside a system call | Not today: nothing calls them |
| `graceful_shutdown.c`, `system_lock.c` | Same kind of wait or limit | No: not in the build |
| `boot_guard.c` watchdog | Started, but its check is never called | No |

NVMe and ATA do not use the tick. They count loops, which is not a real time
limit either.

## 4. What a better clock does not fix

While a system call runs, nothing else does: no other process, no screen
update, no network. The keyboard and mouse controller holds only a few bytes,
so typing during a long write can be lost (from the code, not tested). That
needs disk waits that let other work run (option C).

## 5. Does the earlier clock work (#726) cover this?

No. #726 describes the same cause and nothing was built for it. Only turns were
changed: since PR #147 a turn is 10 ms by the cycle counter, and `pit_init`
measures that counter's speed. Option A builds on it. The clock half of #726
is done with option A; the CPU time half stays open (step 3 below).

## 6. Options

### A. Calculate the time from the cycle counter (recommended)

`pit_tick()` adds the milliseconds that really passed since the last tick,
instead of 1. `pit_get_ticks()` adds the time since the last tick, so it also
moves inside a system call. Its meaning and all callers stay as they are.
Repeated ticks in KVM add nothing, so they do not count twice. Without a usable
counter it counts interrupts as today. About 25 lines in `pit.c`.

Prototype (test build, not pushed), same tests:

| | Today | Prototype |
|---|---|---|
| Slow disk, KVM | 16.7 s behind, then a burst | at most 2 ms behind |
| Slow disk, ticks not repeated | 20.3 s behind for good | at most 2 ms behind the counter; same time as the CMOS clock to the second |
| Drive that does not answer | 144 s (2 min 24 s) in KVM, where each poll is slow | 5.0 s |

"Behind" for the prototype is measured with the counter it uses itself, so the
CMOS clock is the independent check.

Risks:

- **The speed of the counter is measured for 5 ms at start.** 10 starts in KVM
  were within 0.021 % of the host's value (at most 18 s a day). That is like today:
  the timer's divisor already makes the tick 0.015 % fast. One start without KVM
  was 0.09 % off (80 s a day). So `rtc.unix` should follow the CMOS clock (step 2).
- **On old processors the counter can change speed or stop** when the CPU saves
  power. KVM does not tell us whether ours does. Before real hardware is
  supported: compare with the CMOS clock now and then, and go back to counting
  ticks if they disagree.
- **Pausing or restoring a VM** may move the counter. Not tested; it must
  never make the time go backwards. A counter that goes back stops the clock
  in the prototype, so the real version needs a rule for it.
- **AHCI limits become real.** A healthy drive that needs more than 5 s for one
  command, or 1 s to become ready, passes today and would then fail with `-EIO`.
  See question 2.

### B. Leave the tick, repair single places

Use the cycle counter only for the AHCI limits, and the CMOS clock for `rtc.unix`.
Smallest change, same effect for the two worst rows. Everything else in the
table stays wrong, and each new user of the tick can fall into the same trap.

### C. Allow interrupts, or other processes, during disk waits

The only option that also keeps input, network and screen alive. Not before the
beta:

- The kernel was written for system calls that are never interrupted. Every
  list that an interrupt also touches (sleepers, run queues, keyboard and mouse
  queues, memory pressure) would have to be checked.
- An interrupt puts more than 700 bytes on the 16 KB kernel stack, which has no guard
  page yet (`memory-protection.md`).
- Letting other processes run during the wait also needs locks in FAT, NXFS and
  AHCI, which has one command slot and one shared buffer. A mistake there costs files.

### D. Do nothing

Acceptable for a beta in KVM with a working disk. It leaves the long freeze on
a failing disk, and a slow clock wherever ticks are not repeated.

## 7. Plan, if approved

One pull request each:

1. Option A in `pit.c`, with a host test of the calculation (repeated ticks, a
   gap, a counter that goes back, no counter) and a slow-disk QEMU test
   with `lost_tick_policy=discard`. Set the AHCI limit from question 2.
2. `rtc.unix` follows the CMOS clock: read it again when the last reading is
   older than a minute. Never go back because of a rounding difference.
3. CPU time by the cycle counter at each process switch (rest of #726). Can
   wait until after the beta.

Steps 1 and 2 touch every timer in the system. They should be merged at least a
week before the freeze on 2027-01-31, with a full regression. If that is not
possible, take option B for the beta and A after it.

## 8. Questions for the owner

1. Option A before the freeze? Recommended: yes, steps 1 and 2.
2. How long may one disk command take? Recommended: 15 s instead of 5 s.
   Shorter ends a freeze sooner; longer spares a slow but healthy disk or a busy
   host. The computer stands still for that time.
3. Option C as a separate design after the beta? Recommended: yes.

## 9. What was built (2026-12-25)

- **Clock** (`include/drivers/pit_clock.h`, `pit.c`): option A. It never goes
  backwards. When the counter goes back, the time stands still for a moment and
  goes on from there; when the counter stops, or was not usable at start,
  timer interrupts count.
- **Disk** (`ahci_cmd.h`): one command may take 15 s, including the wait until
  the port is ready, which had its own limit of 1 s. The poll limit now
  counts only while the clock stands still; before, fast registers could have
  ended a healthy command earlier. After a timeout the port is reset, which can
  take up to 17 s more when the drive stays silent. NVMe and ATA are unchanged.
- **Unix time** (`include/drivers/wall_clock.h`, `rtc.c`): compared with the CMOS
  clock once a minute, when a program asks. If it was fast it stands still instead of
  going back, unless the difference is more than 2 minutes: then somebody set the clock.
  A clock set with `rtc.set` now also reaches `rtc.unix`, within a minute.
- `desktop_supervisor.c` uses the kernel clock; its own `clock_ms()` is gone.

Measured on the final code in QEMU, with KVM unless noted:

| Test | Runs | Result |
|---|---|---|
| Update on a slow disk, missed ticks repeated (`slow`) | 3 | 16.2 s gap measured, 16.1 s on the host's clock |
| Same, missed ticks lost for good (`lost`) | 6 | the same |
| A write to a drive that does not answer | 5 (3 with lost ticks, 1 without KVM) | 15.0 s each, then the update completes; the clock stays within 0.05 s of the host's; Unix time agrees with the CMOS clock |
| VM paused for 10 s | 2 | the time is right afterwards |
| No cycle counter (`KCFLAGS=-DPIT_TEST_NO_COUNTER`) | 1 | warning in the log; `proctest`, `wintest` and `hang` pass |

Without a cycle counter the old limits stay: the clock stands still during a
system call, and only the poll limit ends a wait for a silent drive.

Still open: CPU time per process (step 3, #726), and other work during disk
waits (#784, after the beta). Not tested: real hardware, VirtualBox, VMware,
Hyper-V, saving and restoring a VM, an NXFS system disk.
