# [ABI] Proposal: kernel threads, futex wait and per-thread TLS

Status: **proposal, waiting for the project owner's review. Nothing here is
implemented, and no syscall number in it is registered.** The owner asked
for this document first ("Proposal first", 2026-11-30) before any kernel
thread code.
Stream: none yet (numbers 70-89 are unallocated; S10 allocates them).
Audited against `main` at 9897c86 (2026-11-30).

## Why

Large applications run work in parallel threads. The Zepra browser has a
network fetch pool, 2 to 4 image-decode workers, page-loader threads and
XHR/fetch threads; its JavaScript engine has a GC helper. NeolyxOS has one
kernel thread per process (`docs/STATUS.md`, "Processes: No threads").

Today `sdk/libc/include/nx/thread.h` (nxlibc) runs a process's threads in
user space, cooperatively, on that one kernel thread
(`docs/ZEPRA_SUPPORT.md`, section 5). That keeps C++ `std::thread` working,
with three hard limits this proposal removes:

| Limit today | Effect |
| --- | --- |
| Any blocking syscall (file read, socket receive, `obj.wait`) stops every thread of the process | A slow network read freezes the browser's UI |
| Threads switch only when they block in nxlibc or yield | A busy worker starves the UI thread |
| No per-thread TLS segment (`PT_TLS`, FS base) | `thread_local`/`__thread` cannot link (`nxapp.ld` refuses it); the C++ exception runtime and `errno` need it for real threads |

## Requirements

1. `nx/thread.h` keeps its API and contract. Programs built against it
   (including `std::thread` through `sdk/cxx/include/bits/gthr-default.h`)
   move to kernel threads by relinking with a new nxlibc, without source
   changes.
2. Blocking: a thread blocked in the kernel blocks only itself.
3. Preemption: the timer preempts any user thread, as it preempts processes
   now.
4. A futex-style wait, so mutexes and condition variables do not enter the
   kernel when uncontended and sleep without spinning when contended.
5. Per-thread TLS through the FS base, the x86-64 System V TLS ABI
   (variant II), so `thread_local` and `__thread` work.
6. Process semantics stay: a fault in any thread ends the whole process; exit
   ends all threads; every resource of every thread returns when the process
   ends (the guarantee `wintest` checks for processes now).
7. No new privilege: a thread can do exactly what its process can.

## Proposed ABI

ABI flag: **`NX_ABI_FLAG_THREADS` = 0x0800** (unallocated today; S10 assigns
it in `docs/kernel/syscall-registry.md`). nxlibc uses kernel threads only
when `nxsys_abi_has(NX_ABI_FLAG_THREADS)`, else it keeps the user-level
implementation. Header: a new `kernel/include/core/nx_thread.h`; handlers in
`kernel/src/core/nx_thread.c` (rule 4 of the registry).

| Number | Name | Arguments | Result |
| --- | --- | --- | --- |
| 70 | `thread.create` | `const nx_thread_desc_t *desc` | thread handle (> 0) or `-errno` |
| 71 | `thread.exit` | `uint64_t value` | does not return |
| 72 | `thread.self` | none | the calling thread's id (> 0) |
| 73 | `thread.result` | `nx_handle_t thread, uint64_t *value` | 0, or `-EAGAIN` while it runs |
| 74 | `futex.wait` | `const uint32_t *addr, uint32_t expected, uint64_t timeout_ms` | 0, `-EAGAIN` (value differed), `-ETIMEDOUT`, `-EFAULT`, `-EINVAL` |
| 75 | `futex.wake` | `const uint32_t *addr, uint32_t count` | number of threads woken |
| 76 | `thread.set_tls` | `uint64_t fs_base` | 0 or `-EINVAL` |
| 77-79 | reserved | | |

```c
typedef struct {
    uint64_t entry;         /* user address: void entry(uint64_t arg) */
    uint64_t arg;
    uint64_t stack_top;     /* user address, 16-byte aligned; the caller allocates the stack */
    uint64_t stack_size;    /* bytes, for fault reporting and validation */
    uint64_t fs_base;       /* initial FS base (the thread's TLS block), may be 0 */
    uint32_t flags;         /* 0; reserved */
    uint32_t reserved;      /* must be 0 */
} nx_thread_desc_t;         /* 48 bytes, frozen */
```

Semantics:

- **`thread.create`** checks that `entry`, the stack range and `fs_base` lie
  in the caller's user window, `flags`/`reserved` are 0, and the per-process
  limit (proposed 256 threads, `-EAGAIN`) and the kernel memory reserve
  allow it (`-ENOMEM`). The new thread starts at `entry` with `RDI = arg`,
  `RSP = stack_top - 8` (call alignment), FPU/SSE state clean, FS base set.
  It returns a handle in the process's handle table (the same table as
  shm/channel handles, closed with `handle.close` 140). Audited
  (`NX_FLAG_AUDIT`) like `spawn`.
- **Joining** uses the existing `obj.wait` (147): a thread handle raises a new
  signal `NX_SIGNAL_EXITED` (0x8) when the thread has ended; then
  `thread.result` returns its `thread.exit` value (or the entry function's
  return, when nxlibc's start routine passes it on). Detaching is closing the
  handle; a thread's kernel resources go when it has ended and no handle
  refers to it.
- **`thread.exit`** ends the calling thread. The last thread of a process
  calling it ends the process with status 0, like `exit(0)`. The user stack
  and TLS block belong to the program; nxlibc frees them after the join.
- **`futex.wait`** atomically (with respect to `futex.wake` and other
  waiters) compares `*addr` with `expected` and, when equal, sleeps until a
  wake on the same address or `timeout_ms` (`NX_WAIT_FOREVER` = no limit).
  `addr` must be 4-byte aligned and in the user window. Futexes are keyed by
  (address space, virtual address): private to the process. Shared-memory
  futexes are not part of this proposal.
- **`futex.wake`** wakes up to `count` waiters on `addr`, FIFO.
- **`thread.set_tls`** sets the calling thread's FS base. The kernel saves
  and restores FS base (`MSR_FS_BASE`, 0xC0000100) on every switch and never
  enables `CR4.FSGSBASE` for user code (user code cannot change FS base
  itself; GS base stays the kernel's).

### TLS layout (user space; the kernel only carries FS base)

nxlibc reads `PT_TLS` from its own program headers at start-up (the image
already maps them; `__ehdr_start`), and for each thread allocates the TLS
block plus a thread control block in variant II: the TLS image below the
TCB, `%fs:0` pointing to the TCB, whose first word points to itself. The
main thread gets its block before constructors run. `nxapp.ld` then keeps
`.tdata`/`.tbss` and adds a `PT_TLS` program header instead of refusing
them. The ELF loader is unchanged: it already ignores `PT_TLS`.

## Kernel changes (outline, for review)

- Split the PCB (`kernel/include/core/process.h`, `process_t`): address
  space, handles, files, limits stay per process; a new `thread_t` holds the
  register frame, kernel stack (16 KiB proposed), FXSAVE area (512 bytes,
  today `process_t.fpu_state`), FS base, state and wait queue links.
- The scheduler (`sched_queue`) queues threads, not processes. Priority and
  app class (`proc.set_class`) stay per process and apply to its threads.
- Blocking calls (`sleep`, `obj.wait`, file and socket waits, `futex.wait`)
  block the calling thread only.
- Faults, `proc.kill`, `exec` and exit stop all threads of the process before
  the address space is torn down; one CPU today, so no cross-CPU shootdown
  is needed yet, but the design keeps a per-process thread list for it.
- `mem.stats`/`proc.info` gain a thread count (an additive field).
- Accounting: thread kernel stacks and futex wait records are charged to the
  process's kernel memory and returned on exit, kill and fault.

## nxlibc and C++ changes (no ABI)

- `nx/thread.h` implementations switch on the flag: mutexes and condition
  variables become futex-based (uncontended lock: one atomic), `nxthread_*`
  wrap 70-76, `errno` moves to TLS.
- `malloc` gains a lock (today it relies on cooperative scheduling).
- `stdio` streams gain per-stream locks.
- `sdk/cxx`: `_GLIBCXX_HAVE_TLS` back on, `thread_local` allowed, the
  `call_once` path through `__once_proxy` replaced by the TLS one;
  `hardware_concurrency()` reports CPUs (1 until SMP).

## Compatibility

- Additive: no existing syscall changes. Programs that never create threads
  see no difference. Programs built with today's `nx/thread.h` keep the
  user-level threads until relinked.
- `thread_local` programs require a kernel with the flag; nxlibc's start-up
  fails with a clear message on an older kernel instead of faulting.

## Security

- All user pointers validated with `syscall_validate_ptr`; descriptors copied
  in once (no double fetch).
- Futex keys include the address space, so one process cannot wake or wait on
  another's futexes.
- Thread creation is rate- and count-limited per process and audited; a
  process cannot exhaust kernel stacks for the system (memory reserve check).
- FS base is validated to the user window, so a thread cannot point it into
  kernel space; GS base and `SWAPGS` handling are unchanged.

## Tests

- Host: futex wait/wake ordering and timeout logic as a pure module, like
  `sched_queue_test`.
- In QEMU, a new `tests/userland/threadtest`: create/join/detach, a thread
  blocked in a channel read while another keeps running, preemption of a
  busy-looping thread, futex mutex stress, a fault in one thread ending the
  process, memory fully returned after exit/kill/fault (as `wintest` checks),
  `thread_local` per-thread values, 256-thread limit.
- `tests/host/libc_thread_test` and `cxx_runtime_test` keep passing in both
  modes.

## Open questions for the owner

1. Block: take 70-79 for threads (leaving 80-89 free), and flag 0x0800?
2. Per-process thread limit (256?) and kernel stack size (16 KiB?).
3. Should `thread.create` accept a name for the Task Manager now (a 16-byte
   field in the descriptor), or later?
4. SMP is out of scope here; confirm that one CPU is acceptable for the first
   version.
