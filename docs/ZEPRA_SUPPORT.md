# Zepra on NeolyxOS: the userspace contract

**Written:** 2026-11-30, against `main` at 9897c86 plus the branch
`claude/userspace-runtime-for-zepra-14bd63`.

This is what a large C++20 GUI program, the Zepra browser first, can rely on
when it is built as a NeolyxOS app: the toolchain and link contract, the C
and C++ libraries, threads, the window protocol, the pixel format, input
events and the syscalls behind them. The last section lists what is still
missing, in the order Zepra will hit it.

Networking and TLS are owned by a separate workstream (stream N and S6) and
are only summarised here.

Everything marked **verified** was checked on this branch: host tests through
nxlibc's Linux syscall shim (`make -C sdk/libc check-host`) and the QEMU run
in [Verification](#verification).

## 1. At a glance

| Need | State | Where |
| --- | --- | --- |
| C++20 compiler | host `g++` 15 | `sdk/cxx/nxcxx.mk` |
| C++ standard library | libstdc++ 15 headers with a NeolyxOS target configuration; out-of-line parts in `libnxcxx` | `sdk/cxx` |
| Containers, strings, algorithms, smart pointers, `function`, `optional`, `variant`, `chrono` | verified | `tests/host/cxx_runtime_test.cc` |
| `std::thread`, `mutex`, `recursive_mutex`, `timed_mutex`, `shared_mutex`, `condition_variable`, `call_once` | verified, cooperative threads (section 5) | `sdk/libc/include/nx/thread.h` |
| Static constructors and destructors, function-local statics | verified (thread-safe guards) | nxlibc `exit.c`, `sdk/cxx/src/cxxabi.cc` |
| `operator new`/`delete`, all C++20 forms incl. over-aligned | verified | `sdk/cxx/src/new.cc` |
| Exceptions, RTTI (`dynamic_cast`, `typeid`) | **missing**: build with `-fno-exceptions -fno-rtti` | section 11 |
| `thread_local` | **missing**: the link fails with a message | section 11 |
| iostreams, `<sstream>`, `<fstream>`, `<regex>`, `<filesystem>`, `<locale>`, `<format>` | **missing** (headers compile, the compiled library parts do not exist) | section 11 |
| Window, XRGB8888 buffer, present, resize, close, keys, pointer, wheel, focus | verified in QEMU (window, present, keys, pointer, close) | section 10 |
| Text clipboard, cursor shapes | available (window protocol 1.3, 2026-12-22) | `docs/desktop/proposals/libnxwindow.md` |
| Popups, drag and drop, other clipboard formats | **missing** | section 11 |
| Heap | 64 MiB per process (`brk`) | section 7 |
| `mmap`/`munmap` | approved (syscalls 11, 12), not implemented | section 7 |
| `mprotect`, executable memory | **missing**: the JavaScript JIT must be compiled out | section 7 |
| Monotonic clock, sleep, timed waits | verified, 1 ms resolution | section 8 |
| Files | open/read/write/seek/stat/readdir/mkdir/rename/unlink; writable under `/tmp`, `/Users`, `/home` | section 9 |
| Fonts | TrueType files in `/System/Fonts`; NXCanvas has a TrueType rasteriser | section 9 |
| Image decoding (PNG, JPEG, GIF, WebP) | **missing** in the OS; Zepra must bring its own | section 11 |
| Networking, DNS, TLS | sockets exist; TLS and DNS are the network workstream's | section 11 |

## 2. Building: compiler, flags, link

The SDK uses the development machine's own `g++` 15 (Linux, or Windows with
MSYS2). No cross-compiler is needed. `sdk/cxx/nxcxx.mk` uses `g++` when it
is version 15, else `g++-15` from PATH, and stops with a message when there
is neither. `make -C sdk/cxx flags` prints every setting below.

CI (GitHub's Ubuntu 24.04, GCC 13) cannot build C++ apps: `build_all.sh`
leaves them off the image when `NX_SKIP_CXX_APPS=1` (set in
`.github/workflows/ci.yml`), and the C++ host tests report SKIP.

```make
include $(NEOLYX_ROOT)/sdk/cxx/nxcxx.mk

app: app.o nxcxx-libs
	$(LD) $(NXCXX_LDFLAGS) -o $@ $(NXCXX_CRT0) app.o $(NXCXX_LIBS)
%.o: %.cc
	$(CXX) $(NXCXX_CXXFLAGS) -O2 -c $< -o $@
%.o: %.c
	$(CC) $(NXCXX_CFLAGS) -O2 -c $< -o $@
```

`sdk/cxx/examples/hello_window/Makefile` is the reference.

### Compile flags (`NXCXX_CXXFLAGS`)

```
-std=c++20 -m64 -march=x86-64 -mno-avx -mno-avx2
-fno-pie -fno-stack-protector -mno-red-zone
-fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables
-U__linux__ -U__gnu_linux__ -U__linux -Ulinux -U__unix__ -U__unix -Uunix
-D__NEOLYXOS__=1 -D__neolyx__=1
-nostdinc -nostdinc++
-isystem <root>/sdk/cxx/include                  NeolyxOS target headers (must be first)
-isystem /usr/include/c++/15                     libstdc++ headers
-isystem /usr/include/<triple>/c++/15            libstdc++ target headers (host)
-isystem <root>/sdk/libc/include                 nxlibc
-isystem <gcc>/include                           compiler's freestanding headers
```

Why each one matters:

- **No AVX.** The kernel saves FPU state with `FXSAVE` (`kernel/src/core/process.c`),
  which does not cover the upper halves of the AVX registers. SSE4.2 and
  below are safe.
- **No red zone, no PIE.** Same as every NeolyxOS user binary.
- **`__linux__` undefined.** The host compiler predefines it; leaving it set
  compiles Linux paths into the app. Test `__NEOLYXOS__` (or `__neolyx__`).
- **C++ is compiled hosted** (no `-ffreestanding`): libstdc++ removes
  `<vector>`, `<string>` and most other headers in freestanding mode.
  `sdk/cxx/include/stdint.h` keeps `<stdint.h>` working in that mode.
- **Include order.** `sdk/cxx/include/bits/` replaces the host's
  `c++config.h` (wrapped, see section 4), `gthr-default.h`, `os_defines.h`,
  `c++locale.h`, `ctype_base.h` and `messages_members.h`. libstdc++'s C
  wrappers (`<cstdlib>`, `<cstring>`, ...) `#include_next` into nxlibc.

C files in the same program use `NXCXX_CFLAGS` (= `NXLIBC_CFLAGS`:
`-std=c11 -ffreestanding ...`). All nxlibc headers are valid C++.

### Link (`NXCXX_LDFLAGS`, `NXCXX_LIBS`)

```
ld -nostdlib -static -no-pie -z noexecstack -T <root>/sdk/libc/crt/nxapp.ld \
   -o app <root>/sdk/libc/build/crt0.o <objects> <app libraries> \
   --start-group <root>/sdk/cxx/build/libnxcxx.a <root>/sdk/libc/build/libnxc.a \
                 $(g++ -print-libgcc-file-name) --end-group
```

- Link with `ld`, not `g++`: the driver would add glibc's start files.
- `libgcc.a` supplies compiler helpers only (128-bit division and the like).
- Never link `desktop/lib/libc_stubs.c`, `desktop/lib/nx_malloc.c` or
  `sdk/crt/rx_mem_neolyx.c` into the same program: they define the same
  functions as nxlibc.

### The binary

- Static ELF64, linked at `0x1000000` (16 MiB), entry `_start` from nxlibc's
  `crt0.o`. The kernel passes `argc`/`argv` (at most 16 arguments of 255
  bytes) and an environment after `argv`.
- `nxapp.ld` keeps `.text`, `.rodata`, `.init_array`, `.data`, `.bss`. It
  discards `.eh_frame`, `.fini_array` and `.comment`, and **refuses to
  link** a program with `.tdata`/`.tbss` (`thread_local`/`__thread`; section 11).
- Install: copy the file to `/apps/<Name>` on the boot volume; add a line to
  `config/image-apps.list` to have `build_all.sh` and `rebuild_image.sh` do
  it. Programs in `/apps` appear in the desktop's app drawer.

### For Zepra's CMake toolchain

Zepra's `cmake/toolchains/neolyxos-x86_64.cmake` (branch
`claude/neolyxos-port` of the Zepra repository) expects a libc++/libc++abi/
libunwind sysroot (`NEOLYXOS_CXXRT`). That runtime does not exist. The C++
runtime that does exist is this one; the toolchain should take its flags from
here instead:

| CMake | Value |
| --- | --- |
| `CMAKE_CXX_COMPILER` | the `CXX=` line of `make -C sdk/cxx flags` |
| `CMAKE_CXX_FLAGS_INIT` | its `CXXFLAGS=` line |
| `CMAKE_C_FLAGS_INIT` | `NXLIBC_CFLAGS` plus the same `-U__linux__ ... -mno-avx` flags |
| link rule | `ld <LDFLAGS> -o <out> <CRT0> <objs> <app libs> <LIBS>` (the `flags` lines) |
| prerequisite | `make -C sdk/libc && make -C sdk/cxx` |

Zepra's own `neolyx_cxxabi.cpp` stand-in (`__cxa_atexit`, guards, `operator
new`) must not be linked with this SDK: nxlibc and libnxcxx define those
symbols, with locking and the full set of `new`/`delete` forms.

## 3. The C library (nxlibc)

`sdk/libc/README.md` is the reference. What a C++ app uses most:

| Header | Notes |
| --- | --- |
| `string.h`, `stdlib.h`, `stdio.h`, `ctype.h`, `math.h`, `time.h`, `errno.h`, `inttypes.h`, `limits.h`, `setjmp.h`, `assert.h` | ISO C11. `printf` is exact for floating point; `%n` is refused. |
| `locale.h` | the `"C"` locale only (`setlocale` accepts `"C"`, `"POSIX"`, `""`) |
| `wchar.h` | `mbstate_t`, `wint_t`, `WEOF` only |
| `stdlib.h` multibyte | `mblen`, `mbtowc`, `wctomb`, `mbstowcs`, `wcstombs`: one byte per character (`MB_CUR_MAX` 1) |
| `stdio.h` | `tmpfile()` (a `/tmp` file removed on close); no `tmpnam` |
| `nx/sys.h` | one `nxsys_*` function per registered syscall (section 6) |
| `nx/thread.h` | threads (section 5) |
| `nx/libc.h` | `nxc_version`, heap statistics, `nxc_debugf` (kernel log) |

Not provided: POSIX (`unistd.h`, `pthread.h`, `sys/*`), signals, wide-character
functions, `fenv.h`, `complex.h`, most C99 math additions (`acosh`, `erf`,
`fma`, `rint`, ...), every `long double` math function (section 11).

`errno` values are NeolyxOS's own (the kernel's, plus library-only numbers
for every `std::errc` name; `errno.h`).

`stdout` and `stderr` go to the kernel debug log (the serial console) until
the kernel passes descriptors 0 to 2 (ABI flag FILEIO). Use them for logging;
lines are prefixed by nothing, so add your own tag.

## 4. The C++ library

### How it is built

There is no prebuilt libstdc++ for NeolyxOS. Programs compile against GCC
15's libstdc++ **headers**, corrected for NeolyxOS:

- `sdk/cxx/include/bits/c++config.h` includes the compiler's own
  `c++config.h` and then fixes every platform macro: extern templates off
  (so `std::string` and friends instantiate inside the program), no ELF TLS,
  no futex, no POSIX clocks or semaphores, no wide characters, the C
  library's missing functions (a generated list: `sdk/cxx/tools/gen_have_list.sh`;
  re-run it after adding functions to nxlibc).
- `bits/gthr-default.h` maps libstdc++'s thread layer onto `nx/thread.h`.

The parts libstdc++ normally compiles into `libstdc++.so` are written for
NeolyxOS in `sdk/cxx/src` (libnxcxx):

| File | Provides |
| --- | --- |
| `new.cc` | every replaceable `operator new`/`delete`, `set_new_handler`, `std::nothrow` |
| `cxxabi.cc` | `__cxa_guard_*` (thread-safe, detects recursive initialisation), `__cxa_thread_atexit`, `__cxa_pure_virtual`, `std::terminate` and handlers |
| `functexcept.cc` | the `std::__throw_*` reporters and `__glibcxx_assert_fail` |
| `hashtable.cc` | `std::_Hash_bytes` (MurmurHash64A), `_Fnv_hash_bytes`, the `unordered_*` rehash policy (prime bucket counts: `tools/gen_primes.py`) |
| `tree.cc` | the red-black tree behind `map`/`set` |
| `thread.cc` | `std::thread`, `std::condition_variable` |
| `misc.cc` | `std::call_once` without TLS, `shared_ptr`'s make_shared tag |
| `chrono.cc` | `steady_clock`, `system_clock`, `this_thread::sleep_for` |

`make -C sdk/cxx check` verifies the archive needs nothing outside nxlibc and
libgcc.

### Errors

C++ is built with `-fno-exceptions`. Where the library would throw
(`vector::at` out of range, `stoi` on bad input, `bad_alloc`, a thread that
cannot start), it writes `[C++] fatal: <exception>: <message>` to the kernel
log and ends the process with status 134. `operator new` calls the installed
`new_handler` first; the `nothrow` forms return `nullptr`.

### Verified header set

`tests/host/cxx_runtime_test.cc` (72 checks) and `cxx_rbtree_test.cc` (804
invariant checks) use: `<algorithm> <atomic> <chrono> <condition_variable>
<cstdio> <cstring> <deque> <functional> <map> <memory> <mutex> <new>
<numeric> <optional> <shared_mutex> <string> <string_view> <thread>
<unordered_map> <unordered_set> <variant> <vector>`. Other header-only
facilities (`<array>`, `<span>`, `<bitset>`, `<list>`, `<queue>`, `<stack>`,
`<tuple>`, `<any>` without RTTI, `<ranges>`, `<bit>`, `<charconv>` for
integers) need nothing more and should work; they are not yet covered by a
test. A use of anything whose compiled part is missing fails at link time
with an undefined `std::` symbol, never at run time.

## 5. Threads

`sdk/libc/include/nx/thread.h` is NeolyxOS's thread API; `std::thread` and
the standard mutexes and condition variables sit directly on it.

```c
int  nxthread_create(nxthread_t *out, nxthread_fn fn, void *arg, size_t stack_size);
int  nxthread_join(nxthread_t t, void **result);
int  nxthread_detach(nxthread_t t);
void nxthread_yield(void);
void nxthread_sleep_ms(uint64_t ms);
int  nxmutex_lock/trylock/timedlock/unlock(nxmutex_t *m, ...);
int  nxcond_wait/timedwait/signal/broadcast(nxcond_t *c, ...);
int  nxonce(nxonce_t *once, void (*fn)(void));
int  nxtls_key_create/delete, nxtls_get/set;   /* 128 keys */
int  nxthread_atexit(void (*dtor)(void *), void *obj);
```

Returns are 0 or a negative errno; misuse is logged with an `nxthread:` prefix.

**Decision (2026-11-30): user-level threads now, kernel threads by
proposal.** The kernel has no threads, and new syscalls need an `[ABI]`
proposal and the owner's sign-off (`docs/kernel/syscall-registry.md`). So
this SDK ships `std::thread` on user-level, cooperative threads with **no
new kernel ABI**, and the kernel design is written up separately for the
owner: `docs/kernel/proposals/threads.md` (threads, futex wait, per-thread
FS base/TLS, numbers 70-76 requested). It keeps the `nx/thread.h` API, so
programs move to kernel threads by relinking.

Until then, `nx/thread.h` runs all threads of a process on its one kernel
thread:

- Scheduling is **cooperative**: a thread runs until it blocks in this API
  (lock, wait, join, sleep) or yields. A loop that never does keeps the other
  threads waiting. Rendering or layout workers must yield between chunks.
- A **blocking syscall** (a file read, `nxsys_obj_wait`, a socket receive,
  a DNS lookup, a blocking `connect`) stops every thread of the process until
  it returns. The scheduler cannot yield inside the kernel. **Only
  non-blocking I/O plus a readiness wait is safe**:
  - sockets: non-blocking mode and the poll/readiness call from the network
    workstream (`sock.setopt`/`sock.poll`, 48-49, PR KetiveeAI/NeolyxOS#79),
    then `nxthread_yield()` or `nxthread_sleep_ms(1..10)` between polls;
  - files: small reads (local FAT reads are short) or a dedicated phase on
    the UI thread;
  - event loops: `nxw_wait_event(&ev, 10..30)` with a short timeout, then
    yield, as `cxxhello` does.
  For Zepra: fetch, decode and loader workers must be written as
  poll-and-yield loops until kernel threads exist.
- One thread runs at a time; `std::thread::hardware_concurrency()` is 1.
- Up to 256 threads per process; stacks are 512 KiB by default (16 KiB to
  64 MiB), from the heap. A stack overrun is detected at the next switch (a
  canary at the stack bottom) and ends the process with a log line.
- `errno` is per thread.

The API and its contract stay the same when kernel threads come (section 11);
only the scheduling properties above change.

## 6. Syscalls an app uses

Programs call the kernel only through nxlibc's `nxsys_*` wrappers
(`sdk/libc/include/nx/sys.h`); the numbers below are for reference
(`kernel/include/core/syscall_table.def`, `docs/kernel/syscall-registry.md`).
Test features with `nxsys_abi_has(flag)`, never with version numbers.

| Number | Call | Use |
| --- | --- | --- |
| 0 | `abi.query` | kernel ABI version and feature flags |
| 1, 2, 3, 4 | `exit`, `sleep` (ms), `time` (ms since boot), `yield` | |
| 5, 13, 9 | `getpid`, `spawn`, `wait` | start other programs |
| 10 | `brk` | the heap (nxlibc's `malloc`) |
| 20-27, 30-35 | `open`, `close`, `read`, `write`, `seek`, `stat`, `fstat`, `unlink`, `readdir`, `mkdir`, `rmdir`, `chdir`, `getcwd`, `rename` | files (section 9) |
| 40-47, 133 | sockets, `net.if_list` | networking workstream |
| 127 | `debug.print` | kernel log |
| 130, 132 | `rtc.get`, `rtc.unix` | wall-clock time (1 s resolution) |
| 140-147, 149-152 | handles, `shm.*`, `chan.*`, `obj.wait`, `port.*` | used by libnxwindow; `obj.wait` waits on several handles |
| 153-156 | `proc.set_class`, memory pressure, `mem.stats` | a browser should listen to memory pressure |

Apps never use `fb.*`, `input.poll` or `cursor.set`: those belong to the
desktop. Windows and input come through the window protocol.

## 7. Memory

- **Heap:** nxlibc's allocator on `brk`, at most **64 MiB per process**
  today. Every block has a checked header: double frees and bad frees end
  the process with a log line. Top-of-heap memory goes back to the kernel.
- **Address space:** the user window is 16 MiB to 256 MiB; the image, heap
  reserve, shared-memory mappings (window buffers, at `0x4000_0000_0000`)
  and the 512 KiB main stack live in it.
- **`mmap`/`munmap`** (syscalls 11 and 12, anonymous private memory) are
  approved by the owner (`docs/kernel/proposals/beta-process-abi.md`,
  section 5) but not implemented: they return `-ENOSYS`. nxlibc will move
  large blocks there when they land.
- **No `mprotect` and no way to make memory executable.** ZepraScript's JIT
  must be compiled out; use the interpreter. A W^X toggle needs a new
  syscall and owner sign-off.
- Window buffers are shared memory and do not count against the heap; the
  per-process shared-memory quota is enforced by the kernel
  (`nxw_frame_begin` returns `-NXW_ENOMEM` when it is exhausted).

## 8. Time

| Clock | Source | Resolution |
| --- | --- | --- |
| `std::chrono::steady_clock`, `nxthread_now_ms()`, `nxsys_time()` | kernel tick counter since boot | 1 ms |
| `std::chrono::system_clock` | real-time clock read once, then advanced by the steady clock | 1 ms (anchor accurate to 1 s) |
| `time()`, `timespec_get()` | real-time clock | 1 s; `time()` is -1 when the clock is not set |
| `clock()` | ms since the program started | 1 ms |

Time zones: UTC only (`localtime` = `gmtime`). Sleeps and timed waits are
rounded up to whole milliseconds and never end early.

## 9. Files, settings, fonts

- **Paths** are at most 255 bytes. A process can have 16 files open.
- **Writable** only under `/tmp`, `/Users` and `/home` (System Integrity
  Protection); everything else is read-only to apps.
- **Settings and profile directory.** NeolyxOS has no per-user directory API
  yet. Until it has one, an app keeps its data in
  `/Users/<user>/Library/<AppName>/` and creates it with `mkdir` on first
  run; with no user name available, `/Users/Shared/Library/<AppName>/`.
  Caches that may be lost go under `/tmp/<AppName>/`. `getenv("HOME")` is
  only set when the launcher passes it; do not depend on it.
- **Fonts:** TrueType files are installed in `/System/Fonts`
  (`NXSans`, `NXSansMono`; `resources/fonts`). The desktop's NXCanvas library
  (`desktop/lib/nxcanvas/nxc_font.c`) parses and rasterises TrueType with
  bounds-checked reads. Zepra can read the files directly with its own font
  stack (FreeType builds against nxlibc: it needs only ISO C).

## 10. The window protocol

Apps use **libnxwindow** (`sdk/nxwindow/nxwindow.h`; spec
`docs/desktop/proposals/libnxwindow.md`), never the raw protocol
(`nxwin_proto.h`, window protocol 1.1, spec
`docs/desktop/proposals/nxserver-window-protocol.md`). The header is valid
C++. Build `sdk/nxwindow`, add `-I sdk/nxwindow -idirafter desktop/include
-idirafter kernel/include/core`, and link `sdk/nxwindow/libnxwindow.a`
(self-contained). Use **`-idirafter`**, not `-I`, for the two kernel and
desktop folders: `kernel/include/core` has its own `syscall.h` and
`memory.h`, which would hide the C library's headers of those names and
break libstdc++ (found by the Zepra port).

### Calls

```c
int  nxw_connect(nxw_display_info_t *info);          /* once per process */
void nxw_disconnect(void);
int  nxw_window_create(const nxw_window_desc_t *desc, nxw_window_t **out);
int  nxw_window_destroy(nxw_window_t *w);
int  nxw_window_set_title(nxw_window_t *w, const char *title);
int  nxw_window_get_size(nxw_window_t *w, uint32_t *wd, uint32_t *ht, uint32_t *state);
int  nxw_frame_begin(nxw_window_t *w, nxw_frame_t *f);   /* -NXW_EBUSY until FRAME */
int  nxw_frame_commit(nxw_window_t *w, const nxw_rect_t *damage, uint32_t count);
int  nxw_poll_event(nxw_event_t *ev);                /* never blocks */
int  nxw_wait_event(nxw_event_t *ev, uint64_t timeout_ms);
int  nxw_shell_open(nxw_window_t *w, const char *path);  /* 1.1: open a file or folder */
nx_handle_t nxw_connection_handle(void);             /* for obj.wait with other handles */
```

All return 0 (or a count) or a negative errno and log failures with `[NXWIN]`.
libnxwindow is single-threaded: call it from one thread (the UI thread).

### The pixel buffer

- One buffer per window, owned by the library, in shared memory that the
  window server maps read-only and draws without copying.
- **Format XRGB8888:** each pixel is one `uint32_t` `0x00RRGGBB` (bytes in
  memory: B, G, R, X). The top byte is ignored; there is no alpha.
- Row `r` starts at `pixels + r * (stride / 4)`; `stride` is in bytes and may
  be larger than `width * 4`.
- Draw only between `nxw_frame_begin` and `nxw_frame_commit`. After a commit
  the buffer is busy until `NXW_EV_FRAME` (the server has presented it);
  `nxw_frame_begin` returns `-NXW_EBUSY` meanwhile. Contents persist between
  frames, so redraw only what changed and pass damage rectangles to the
  commit (`count` 0 = whole buffer; more than `NXW_DAMAGE_MAX` are merged).
- After a size change the next `nxw_frame_begin` gives a new zeroed buffer
  and sets `frame.full = 1`: redraw everything.
- Maximum window size and count come from `nxw_display_info_t`
  (`max_size`, `max_windows`).

This matches Zepra's software render path: render into a CPU buffer in the
same layout and commit damage.

### Events

```c
typedef struct {
    uint32_t      type;         /* NXW_EV_* */
    nxw_window_t *window;
    union {
        struct { uint32_t width, height, state; } configure;   /* NXW_STATE_* */
        struct { uint32_t commit_seq; uint64_t time_ms; } frame;
        struct { uint8_t scancode, ascii, pressed, modifiers; uint32_t time_ms; } key;
        struct { uint32_t kind; int32_t x, y; uint32_t buttons; int32_t wheel; uint32_t time_ms; } pointer;
        struct { uint16_t op; int32_t code; } error;
        struct { char path[NXW_PATH_MAX]; } open_path;
    };
} nxw_event_t;
```

| Event | Meaning |
| --- | --- |
| `NXW_EV_CONFIGURE` | size or state changed: `NXW_STATE_MAXIMIZED`, `TILED`, **`ACTIVE` (the window has the keyboard focus)**. Focus changes arrive as CONFIGURE with or without `ACTIVE`. |
| `NXW_EV_FRAME` | the last commit is on screen; the buffer is free |
| `NXW_EV_KEY` | to the focused window. `scancode` (PS/2 set 1), `ascii` (0 when none), `pressed` 1/0, `modifiers` `NXW_MOD_SHIFT`/`CTRL`/`ALT`/`NX`. Shell shortcuts never reach apps. |
| `NXW_EV_POINTER` | to the window under the pointer, content-local coordinates. `kind`: `MOTION`, `BUTTON`, `ENTER`, `LEAVE`, `WHEEL`; `buttons` held: `NXW_BUTTON_LEFT` 1, `RIGHT` 2, `MIDDLE` 4; `wheel` signed steps |
| `NXW_EV_CLOSE` | the close button: save, then `nxw_window_destroy` |
| `NXW_EV_OPEN_PATH` | the shell asks the window to show a path |
| `NXW_EV_ERROR` | an asynchronous request was refused |
| `NXW_EV_DISCONNECTED` | the window server went away; every window is gone |

Text input is the `ascii` byte of key events: there is no Unicode text input
or input method yet.

### Not in the protocol yet

Popup and menu surfaces, drag and drop, clipboard formats other than text,
translucent windows, scale factor (assume 1). Each needs a protocol proposal.
Cursor shapes and the text clipboard are in protocol 1.3 (libnxwindow
`nxw_window_set_cursor`, `nxw_clipboard_set_text`, `nxw_clipboard_get_text`).

## 11. What is missing

Zepra's `docs/neolyxos/PORTING.md` (branch `claude/neolyxos-port`) numbers
its requests N1-N15. Where they stand after this branch:

| Zepra item | State |
| --- | --- |
| N1 C++ runtime | **Partly**: this SDK links C++20 programs built with `-fno-exceptions -fno-rtti`. Zepra's smoke program needs `__gxx_personality_v0`/`_Unwind_Resume`, so it needs gap 1 below (or a no-exceptions build of its sources). |
| N2 nxlibc for C++ | **Done**: every nxlibc header is C++-safe (`nx/cdefs.h`), `nxwindow.h` too; `exit()` runs `__cxa_atexit` handlers; `wchar.h` types. `dl_iterate_phdr` comes with the unwinder (gap 1). Kernel headers used by apps still spell `_Static_assert` (the SDK maps it). |
| N3 C++ linker script | `sdk/libc/crt/nxapp.ld` serves C++ without exceptions (keeps `.init_array`, refuses TLS). Zepra's `zepra_nxapp.ld` (keeps exception tables) is the model for gap 1. |
| Include shadowing | Use `-idirafter` (section 10); documented, no header moved. |
| N7 heap, N8 threads, N9 W^X, N10 protocol 1.2, N12 image size, N13 app folders | Open: gaps 5, 3, 6, 9 below; N12 and N13 (installing an app folder from `config/image-apps.list`) are not started. |
| N4-N6 networking | Network workstream (PR KetiveeAI/NeolyxOS#79 has C++-safe `nxtls`/`nxcrypto` headers). |
| N14 `browser_session.c` | **Done**: removed from the kernel. The desktop starts `/apps/Zepra` as an ordinary app (`g_disk_apps` in `desktop/shell/desktop_shell.c`), with no arguments, and follows its windows by process, so page titles are free to change. NeolyxOS Rescue starts it with `--recovery` (`docs/RECOVERY.md`): temporary profile, no extensions, no writes to the user's data. |


In the order Zepra is likely to need it. "ABI" means a new syscall or a
protocol change, which needs an `[ABI]` proposal and the owner's sign-off
(`docs/kernel/syscall-registry.md`).

| # | Gap | Effect on Zepra | Path |
| --- | --- | --- | --- |
| 1 | **Exceptions and RTTI** | Zepra uses `try`/`catch`/`throw` and `dynamic_cast` widely; it cannot compile with `-fno-exceptions -fno-rtti` as is | Build GCC 15.2's `libsupc++` and `libgcc_eh` unwinder from source against nxlibc and `bits/gthr-default.h`; keep `.eh_frame`/`.gcc_except_table` and add `PT_GNU_EH_FRAME` (`--eh-frame-hdr`) in `nxapp.ld`; provide `dl_iterate_phdr` or `__register_frame_info`. No ABI change. |
| 2 | **Compiled libstdc++** (iostreams, `<sstream>`, `<fstream>`, `<locale>`, `<regex>`, `<filesystem>`, `<format>`, `<random>`'s `random_device`, `<future>`) | link errors on first use | Build GCC 15.2's `libstdc++-v3/src` with this target configuration against nxlibc (replaces most of `sdk/cxx/src`). `random_device` also needs `random.get` (57, proposed). `<filesystem>` needs nxlibc directory functions. |
| 3 | **Kernel threads**, a futex-style wait, per-thread FS base | Cooperative threads only; a blocking call stalls the process; `thread_local` cannot link | `docs/kernel/proposals/threads.md`, **waiting for the owner's review**. `nx/thread.h` keeps its API. |
| 4 | **`thread_local` / TLS segment** | link refused today | With item 3: the kernel maps `PT_TLS` per thread and keeps FS base. GCC has no emulated TLS on x86_64. (`__emutls_get_address` exists in nxlibc for compilers that emit it.) |
| 5 | **Heap beyond 64 MiB** | a browser needs far more | Implement the approved `mmap`/`munmap` (11, 12) and teach nxlibc's `malloc` to use them for large blocks; then raise the 256 MiB user window (decision D7). |
| 6 | **`mprotect`/executable memory, NX bit** | no JIT | Later item: ABI and `EFER.NXE`. Not a blocker: Zepra builds ZepraScript with the JIT off (`ZEPRA_ENABLE_JIT=0`) and the interpreter is enough for the first runs. |
| 7 | **C99 math and `long double` math** in nxlibc (`acosh`, `asinh`, `atanh`, `expm1` exists, `erf`, `tgamma`, `fma`, `rint`, `nearbyint`, `remainder`, `nextafter`, `logb`, `*l` forms) | `std::acosh` etc. absent (JavaScript `Math` needs several) | nxlibc work on the existing extended-precision kernels; then re-run `sdk/cxx/tools/gen_have_list.sh` and drop the two `C99_MATH` lines in `c++config.h`. |
| 8 | **Wide characters**, UTF-8 multibyte | no `std::wstring`, `wchar_t` streams | nxlibc `wchar.h` functions, then turn `_GLIBCXX_USE_WCHAR_T` back on. |
| 9 | **Popups, Unicode text input** (clipboard and cursor shapes: done, protocol 1.3) | menus, non-ASCII typing | Window protocol proposals (S1). |
| 10 | **Image decoders** | the OS has none for web formats (NXCanvas reads NXIB only) | Zepra brings its own decoders, built against nxlibc. |
| 11 | **Networking, DNS, TLS** | | Network workstream (sockets exist; `net.resolve` and TLS are in progress). |
| 12 | **Per-user directories, environment** | profile location is a convention (section 9) | A user-directory API from the desktop or the kernel. |

## Verification

On this branch, 2026-11-30:

- `make -C sdk/libc check-host`: every nxlibc host suite, plus
  `libc_thread_test` (151 checks: threads, mutex FIFO hand-off, timed locks,
  condition variables, once, keys, emulated TLS, 255 threads, a
  producer/consumer stress run), `cxx_runtime_test` (72 checks) and
  `cxx_rbtree_test` (804 checks), all passing.
- `make -C sdk/cxx check`: libnxcxx needs only nxlibc and libgcc.
- QEMU (OVMF, KVM, 2 vCPU, 4 GiB), with the input line from
  `scripts/regression.sh` (`--run cxxhello:300 --input "cxxhello:[CXXHELLO]
  ready for input:sendkey h;sendkey i;sendkey x;mouse_move 12 8;mouse_button
  1;mouse_button 0;mouse_move 100 -100;mouse_move 109 -100;mouse_button
  1;mouse_button 0"`): `/apps/cxxhello` ran the C++ self-test inside
  NeolyxOS (72 checks pass), opened its window centred on the 1280x800
  screen, presented frames drawn by four `std::thread` workers, received the
  three keys and the click with correct content-local coordinates, closed on
  the close button, exited with status 0, ran its static destructors
  (`[CXXHELLO] RESULT: PASS` is printed from one) and all 207 of its pages
  went back to the kernel.
- The same boot also ran memprobe, fdtest, shmtest, ipc_test, wintest,
  nxwtest and nxgpudemo before cxxhello, to check that the nxlibc changes
  (exit handlers, errno, headers) break no existing program.

Not verified: a resize driven by the user (CONFIGURE with a new size is
handled the same way as the first one), real hardware.

`cxxhello` (`sdk/cxx/examples/hello_window`) stays on the image as the
reference app: open it from the app drawer, type, click, resize, close.
