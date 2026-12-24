# Proposal: memory protection for the kernel and programs

Status: **approved by the owner on 2026-12-24: all 8 decisions of section 9
as recommended. Step 1 is built (section 10); steps 2 to 5 follow before the
beta, one pull request each. No protection is turned on yet.** "Today" in
sections 1 to 3 means before step 1. The prototype of section 2 was not
pushed.
Ops task: #184 (`docs/security/weak-points-2026-11-30.md`, item 1).
Checked against: `main` at c9955f9 (PR #143), 2026-12-24. Section 3.6 was
measured again at 1379f76 (PR #150), after the NXFS fixes of PR #144.

## 1. The problem

A mistake in the kernel or in a program can today be turned into running
an attacker's code, because no memory is protected against it. Every point
of the 2026-11-30 audit was checked again and is still true:

| Protection | Today on `main` | Where |
|---|---|---|
| NX (memory that cannot run code) | Off. `PAGE_NX` is defined and never used, `EFER.NXE` is never set | `paging.c:37`, `arch.S` (`syscall_enable` sets only `SCE`) |
| NX for programs | The stack, heap, `mmap`, shared memory and read-only data of every program can run code | `addrspace.c:426`, `:579`; `elf.c` passes only the write flag |
| Kernel identity map (0 to 4 GB, RAM up to 64 GB, framebuffer) | Writable and executable | `paging.c` (`paging_init`, `ram_map_range`) |
| Read-only kernel code | No. Code and constants can be overwritten; the linker script does not even page-align them (`.text` and `.rodata` share a page) | `kernel/linker.ld` |
| Guard page under kernel stacks | No. 16 KB from the page allocator, whatever lies below is overwritten | `process.c:425` |
| SMEP (kernel must not run program code) | Off | `CR4` is only read, for the crash report |
| SMAP (kernel must not touch program memory by accident) | Off | same |

What is already in place and helps: a program cannot reach kernel memory,
its own code pages are read-only, its stack has a guard page, and page faults
(#PF), #GP and double faults (#DF) run on their own stacks (IST), so a kernel
stack overflow into a guard page can be **reported** instead of resetting the
machine.

One correction to the audit: the firmware used here (OVMF) hands over with
`EFER.NXE` and `CR0.WP` already on, although the kernel sets neither. So a
missing NX bit in the page tables is all that makes memory executable in the
VM. Other firmware may differ, so the kernel must set both itself.

## 2. What the prototype showed

QEMU/KVM `pc` machine, 1 CPU, 1 GB, OVMF, Intel Core i5-13600K host. One
kernel source, each protection behind a build switch. A test program
(`mptest`) tried each forbidden thing.

| Attempt | Without protection | With protection |
|---|---|---|
| Program runs code on its stack, heap, `data`, `bss`, `mmap`, shared memory, read-only data (7 cases) | all 7 ran | all 7 stopped, only that program ended |
| Program writes to its own code | stopped | stopped |
| Kernel writes to its own code | went through | kernel stop, right address |
| Kernel writes to a constant | went through | kernel stop, right address |
| Kernel runs code in its data | went through | kernel stop, right address |
| Kernel runs code in a program's page (SMEP) | went through | kernel stop, right address |
| Kernel overflows a 16 KB stack | **went through without any message** | kernel stop at the guard page |
| Kernel reads program memory directly (SMAP) | went through | the first `input.poll` of the desktop stops the machine: see 3.2 |

**Existing programs.** All tests of `scripts/regression.sh` ran in one boot of the
image with NX, read-only code, guards and SMEP on (26 runs, among them the
window, clipboard, GPU, C++, network, process and memory-pressure tests).
25 passed. `tlstest` failed because the test server of another checkout, with
other certificates, was answering on the host's port 8443; repeated with its
own server it passed. The deepest kernel stack seen was 7.1 KB
(`fdtest`), with 18 stacks in use at most.

**Cost.** CPU cycles, best of 15 rounds:

| Operation | Off | NX, read-only code, guards, SMEP | The same plus SMAP in audit mode |
|---|---|---|---|
| Smallest system call (`getpid`) | 308 | 309 | 309 |
| System call with an 8-byte copy | 688 | 687 | 682 |
| Read a 64 KB file | 23.8 million | 23.8 million | 23.6 million |
| `mmap` and `munmap` of 1 MB | 460,000 | 408,000 | 419,000 |
| `yield` | 377 | 376 | 376 |

The differences are within the variation between boots. The desktop was ready
after 12 s in every case. The kernel map needs 6 more page-table pages (24 KB).
The stack block needs 5 MB with 16 KB stacks.

**Missing features.** On a virtual CPU without SMEP and SMAP, and on one
without NX as well, the kernel started, kept the other protections and
`mptest` finished.

**Finding direct accesses.** In audit mode each direct access to program
memory is logged once and then allowed. It saw every entry of the list in 3.2
except `bind` and `accept` in number 10, and number 11, and it found one
place that reading the code had missed (number 12). So the audit mode is
worth keeping for step 6. It only sees paths that ran.

**The crash report needs a fix too.** After the stack overflow the report
printed the exception, the address and the registers, then read the stack
itself, hit the guard page again and stopped half way. It must check that a
stack address is mapped before reading it (`isr_handler.c:214`).

**Not tested:** AMD CPUs, real hardware, firmware other than OVMF, q35,
more than 1 GB of memory, NXFS disks, setting AC from a program,
and SMAP fully on.

## 3. What breaks, exactly

### 3.1 Code that must change first

| Place | What happens if it is not changed |
|---|---|
| `paging.c:40` `PAGE_MASK` covers bits 12 to 63 | With NX set, bit 63 is taken as part of the address: the next table walk faults. It must be `0x000FFFFFFFFFF000`, as `PTE_ADDR_MASK` in `addrspace.c` |
| `paging.c:165` `split_2mb_page` | Keeps only the low 9 flag bits, so NX is lost, and makes all 512 small pages writable; it does not flush the TLB. The kernel map is built from 2 MB pages, so read-only code and guard pages always go through this function |
| `kernel/linker.ld` | `.text`, `.rodata` and `.data` must start on their own pages. Cost: 8.5 KB more in `kernel.bin` (964,771 to 973,315 bytes; the limit is 7 MB) |
| `addrspace_create` | Copies the kernel's page directory for the first 1 GB **by value** into each process. A page removed or changed there later is not seen by programs already running. Every change to the kernel map below 1 GB must be made at boot, before the first program |
| `addrspace_map_alloc` | When two segments share a page it adds the write right. It needs the same rule for the execute right |
| `desktop/user.ld` | See 3.3 |

### 3.2 Where the kernel reads or writes program memory directly (SMAP)

Most system calls use `syscall_copy_from_user`, `syscall_copy_to_user` and
`syscall_strncpy_from_user`; two or three instructions there cover them all.
These places check the address and then use it directly. With SMAP each one
stops the kernel on first use:

| # | Place | Access |
|---|---|---|
| 1 | `nx_input.c:33` `input.poll` | writes the events |
| 2 | `nx_file.c:325` `read` | the file system writes into the program's buffer (FAT, NXFS, ramfs) |
| 3 | `nx_file.c:358` `write` | the file system reads from it |
| 4 | `nx_file.c:658` `readdir` | writes the entries |
| 5 | `net/nx_sock.c:38` `sock.poll` | reads the socket list |
| 6 | `net/nx_sock.c:65` `net.resolve` | reads the name |
| 7 | `nx_cursor.c:190` `cursor.image` | reads the picture |
| 8 | `nx_fb.c:154` `fb.flip_rects` | reads pixels (every frame) |
| 9 | `nx_fb.c:276` `fb.flip` | reads pixels, several loops |
| 10 | `syscall.c:746-783` socket `bind`, `accept`, `connect`, `send`, `recv` | `tcpip.c` uses the pointer, and `connect`, `send` and `recv` can **sleep** while holding it |
| 11 | `syscall.c:689` `nxgame.input` | writes the state (never active today) |
| 12 | `nx_procinfo.c:197` (process list) | clears the fields a newer program knows and this kernel does not |

Two rules follow. The SMAP exception (`stac` ... `clac`) must never be open
while the kernel can sleep, because `sched_switch` does not save that flag:
number 10 needs a kernel buffer, not a wrapper. And the `SYSCALL` flag mask
must also clear AC: it is `0x0700` today (`arch.S`), so a program can set AC
itself and switch SMAP off for its own system calls. The interrupt entry
needs a `clac` for the same reason.

Writes made by the kernel for a program through the identity map
(`addrspace_copy_in`, program loading, `exec` arguments) are not affected.

### 3.3 Programs with writable and executable segments

All programs in the image were checked. Eight have one single segment
that is readable, writable and executable: the **desktop**, Files, Notes,
TaskManager, Settings, Store, Calculator and `nxuitest`. The cause is one
file, `desktop/user.ld` (also used by `sdk/reox.mk`), which does not align
its sections. Three added `ALIGN(4096)` lines fix all of them: after a full
rebuild all 45 programs, the desktop included, have separate code and data.
No program asks for an executable stack.

Without that fix NX still works, but those eight keep code pages that can
be written, and the desktop is the most privileged of them.

A program installed later that still has such a segment: see decision 6.

### 3.4 Code made at run time

None in the tree: no JIT, no trampolines, no executable stacks, and `mmap`
accepts only read or read and write. The Zepra browser builds its JavaScript
engine with the JIT off (`ZEPRA_ENABLE_JIT=0`, `docs/ZEPRA_SUPPORT.md`,
gap 6), so NX does not block it. A JIT later needs its own ABI proposal
(change a mapping between writable and executable, never both).

### 3.5 Firmware and the loader

- **Firmware runtime calls:** the kernel makes none. Only the loader calls
  the firmware, before `ExitBootServices`. Nothing breaks. If the kernel
  ever calls runtime services, their code pages must stay executable.
- **Handover:** the loader does not change. The kernel runs on the
  firmware's page tables until `paging_activate()` in `nx_kernel_start`,
  after the drivers and storage start. The protections therefore begin just
  before the desktop starts, not at the first instruction. No program runs
  before that point. `CR0.WP` is inherited from the firmware today; the kernel
  must set it itself, or read-only pages do not bind the kernel.
- **Strict firmware:** the loader puts the kernel in `EfiLoaderData` memory
  (`boot/main.c:404-410`). Firmware that marks data memory as not executable
  would fault on the jump to the kernel. That is a problem of today's loader,
  not of this proposal, and the OVMF used here does not do it. The fix
  (`EfiLoaderCode`) changes the boot flow: decision 8.
- **Sleep:** `power_suspend` restores CR0, CR3 and CR4 but not EFER. Real S3
  resume does not exist today; when it is built, EFER must be restored before
  CR3, or the first NX page faults.

### 3.6 Are the kernel stacks large enough?

A guard page turns a silent overwrite into a stop. So the question is
whether overflows happen now. These are the compiler's own stack figures
(`main` at 1379f76), added up along the deepest call chain, with calls
through function pointers to the file systems and disk drivers included:

| Stack | Deepest path | Needed (bytes) | Size (bytes) |
|---|---|---|---|
| Kernel stack of a program | start a program (`sys_spawn_ex`), with the system call entry | 9,728 | 16,384 |
| Same | timer interrupt while the program runs | 8,104 | 16,384 |
| Same | rename a file on FAT, the deepest file operation, with the entry | 8,312 | 16,384 |
| Boot stack, later the idle stack | `kernel_main`, then a timer interrupt when idle | 13,040 | 16,384 |
| Emergency stack for page faults | end a program after a page fault | **8,048** | **8,192** |

System calls run with interrupts off, and the timer does its larger work only
when it interrupts a program or the idle loop. So the first two rows never
add up.

- **NXFS is no longer a problem.** Before PR #144 creating a file on NXFS
  needed 22.4 KB. The 4 KB buffers are on the heap now, and the deepest NXFS
  operation needs 2.1 KB.
- **The page-fault stack is the tight one.** About 0.1 KB is left. The path
  can also sleep (it may wait for the network while closing the program's
  sockets), and all programs share this one stack, so a second program that
  faults meanwhile would overwrite it. This is from reading the code; it was
  not reproduced. Step 5 fixes it.
- **Code that is compiled out does not fit:** the kernel terminal's package
  commands (`BOOT_MENU_TOOLS`, up to 28 KB) and the old kernel installer
  (`INSTALLER_WRITES_TARGET`, 18.2 KB; open PR #152 removes it). Both run on the
  16 KB boot stack, and neither is in an image for users.

Limits of these figures: they are sums, not measurements; recursion is
counted once, and a few calls through function pointers could not be
followed. The deepest use seen in the prototype was 7.1 KB.

Kernel stacks cannot simply move to a new virtual area: FAT reads and writes
the disk through buffers on the stack, and the disk driver takes their
address as the physical address. The stacks must stay in identity-mapped
memory. Hence the design in step 5: one block reserved at boot, cut into
slots with a guard page each, for the 256 processes the kernel allows.

## 4. CPUs without a feature

Read CPUID once, before the kernel page tables are built. Set only what the
CPU has. Never refuse to start. One line per boot, always, in the serial and
boot log:

```
[SEC] NX on, SMEP on, SMAP off (not supported by this CPU), kernel code read-only, stack guards on
[SEC] WARNING: NX off (nonx.flg): programs and data can run code
```

Rules: with NX missing, bit 63 must never be written to a page table (it is
a reserved bit then, and faults), so all code goes through one variable that
is 0 on such a CPU. Read-only code and guard pages need no CPU feature.

## 5. Steps

Each step is one pull request that can be merged, tested and turned off alone.

| Step | Content | Needed before the beta? | Risk |
|---|---|---|---|
| 1 | Groundwork, no change in behaviour: `PAGE_MASK`, `split_2mb_page`, linker alignment for the kernel and `desktop/user.ld`, CPU detection and the `[SEC]` line, a build check that fails on a writable and executable segment, clear AC on system call entry, make the crash report check a stack address before reading it | **Yes** | Low |
| 2 | NX for program stack, heap, `mmap`, shared memory, data and read-only data | **Yes** | Low |
| 3 | SMEP | **Yes** | Low |
| 4 | Kernel code read-only, everything else in the kernel map not executable, `CR0.WP` on | **Yes** | Medium |
| 5 | A guard page under every kernel stack (16 KB, as today), from a block reserved at boot; the same for the boot stack and the emergency stacks; end a crashed program on its own kernel stack, not on the emergency stack | **Yes** | Medium |
| 6 | Replace the direct accesses of 3.2 with the copy helpers or kernel buffers; the audit mode of section 2 to prove none is left | Can wait; good to have | Medium (file, socket and display paths) |
| 7 | SMAP on | **After the beta** | High until 6 has run for a while: one missed place stops the machine |

Not covered here, and not for the beta: ASLR, stack canaries, moving the
kernel to high addresses, an ABI for JIT code.

**Why SMAP waits.** The others stop an attack that has already found a bug.
SMAP does too, but it also turns each forgotten direct access into a stopped
machine, and the forgotten ones are by definition on paths no test covers.
The direct accesses are all checked against the program's own window today.

**Order and time.** Steps 1 to 5 before the freeze on 2027-01-31, in this
order. Step 5 last, because it alone changes memory use. If time runs short,
step 5 is the one to drop, and then the beta notes must say so.

### Step 5 in detail

256 slots of 5 pages (1 guard, 4 stack) is 5 MB reserved at boot. This is
what the prototype ran. The stacks keep their 16 KB: the deepest path needs
9.7 KB (3.6), so about 6 KB is left.

To keep it that way, the build should fail when a kernel function uses more
than 4 KB of stack, with a short list of the known exceptions.

## 6. How to turn a step off

The loader already passes switches from empty files in `\EFI\BOOT\`
(`novirtiogpu.flg`, `diagnose.flg`) in the boot flags word. Four free bits
of the same word would be used: `nonx.flg` (steps 2 and 4), `nosmep.flg`,
`noguard.flg`, `nosmap.flg`. A loader that does not know them sends 0, which
means "all on". The file can be created from another computer, or by mounting
the image, when the machine does not start.

Programs cannot turn protection off this way: `/EFI` is read-only for them
(`kernel/src/fs/sip.c:65`). Every switch that is used is logged as a warning.
This adds meaning to bits in the boot information: decision 5.

## 7. Tests

`tests/userland/mptest` (to be added with step 2) starts itself once per case.
The child tries the forbidden thing and must be stopped (exit status 142):

| Case | Step |
|---|---|
| Run code on the stack, heap, `data`, `bss`, `mmap`, shared memory, `rodata` | 2 |
| Write to its own code | already stopped today, kept as a check |

A forbidden thing done by the kernel stops the machine by design, so each of
these is one boot with a test-only kernel build and expects a crash report
with the right address: run a program's page (step 3), write kernel code and
constants, run kernel data (step 4), overflow a kernel stack (step 5), read
program memory outside the helpers with AC set by the program (step 7).

For every step also: `scripts/regression.sh`, the CI smoke boots, a boot with
each switch file, and a boot on a virtual CPU without NX, SMEP and SMAP.

## 8. Risks

| Risk | How it shows | What limits it |
|---|---|---|
| A program writes to its constants or runs data and nobody noticed | It is stopped with a page fault in the log | Check of all image programs (3.3); `nonx.flg` |
| Kernel writes to its own code or constants somewhere | Kernel stop with the address | Prototype runs (section 2); switch |
| A path uses more than 16 KB of kernel stack | Kernel stop naming the guard page, instead of silent damage | Figures in 3.6; `noguard.flg` |
| Reserved bit or feature handled differently on AMD | Fault at `paging_activate` | Not tested on AMD; needs one run before the freeze |
| 5 MB less memory | 1 % of a 512 MB guest | `noguard.flg` |

Compatibility: no system call changes, no structure changes, no program has
to be rebuilt except for the alignment fix. A third-party program that runs
code from its data would stop working; none is known.

## 9. Decisions for the owner

All decided on 2026-12-24, each as recommended.

1. **Which protections go into the public beta?** Recommended: steps 1 to 5
   (NX, SMEP, read-only kernel code, stack guards). SMAP after the beta.
   Alternative: steps 1 to 4 only, and stack guards later too.
2. **Kernel stack size.** Recommended: keep 16 KB and add a guard page, 5 MB
   reserved at boot. The deepest path needs 9.7 KB. Alternative: 32 KB with a
   guard page, 9 MB, for more reserve; nothing known needs it.
3. **What happens when the kernel hits one of these protections?**
   Recommended: stop with a crash report, as for every kernel fault today.
   Going on after proof of memory damage risks the user's files.
4. **A CPU without a feature.** Recommended: start anyway, use what there is,
   log a clear warning. Alternative: refuse to start without NX.
5. **Off switches.** Recommended: yes, the four files of section 6, using free
   bits in the existing boot flags word. This is a small change to the boot
   information. Alternative: no switches, and a fix means a new image.
6. **Programs with a writable and executable segment.** Recommended: fix ours,
   fail the build on a new one, and for the beta still load others with a
   warning in the log. Refuse them after the beta. Alternative: refuse at once.
7. **SMAP preparation (step 6) before the beta?** Recommended: only if steps 1
   to 5 are merged by 2027-01-17; otherwise after the beta.
8. **Loader memory type** (`EfiLoaderCode` for the kernel, 3.5). Recommended:
   not for the beta, since it is VM only and OVMF does not need it. Do it
   before the first release for real hardware.

## 10. What was built

**Step 1, 2026-12-24. No change in behaviour, so it has no off switch.**

| Part | Where |
|---|---|
| Page table entries: the address no longer includes bit 63; splitting a 2 MB page keeps exactly its rights, NX included, and drops the old translation | `arch/x86_64/page_entry.h`, `paging.c` |
| Kernel code, constants and data start on their own pages | `kernel/linker.ld` |
| The same for the desktop and the programs built with its linker script | `desktop/user.ld` |
| One `[SEC]` line per boot: what the CPU has and what is on, and a warning without NX | `arch/x86_64/cpu_protect.h`, `cpu_protect.c` |
| AC is cleared on system call entry | `arch.S` |
| The crash report says "not mapped" instead of failing on a bad stack address | `isr_handler.c` |
| `build_all.sh` stops when the kernel, the desktop or a program of the image has memory that is writable and executable, or asks for an executable stack | `scripts/check_elf_segments.sh` |

The `[SEC]` line in step 1 shows the real state, for example:

```
[SEC] CPU has: NX yes, SMEP yes, SMAP yes. Now: NXE on, WP on, SMEP off, SMAP off
```

Tested: host tests (`page_entry_test` and `elf_segments_test` are new); in
QEMU, 1 CPU and 1 GB, every test of `scripts/regression.sh` in one boot, a
boot with virtio-gpu, a boot on a CPU without NX, SMEP and SMAP, and a
throwaway kernel that crashes with an unmapped stack pointer: its report is
complete. Not tested: AMD and real hardware.
