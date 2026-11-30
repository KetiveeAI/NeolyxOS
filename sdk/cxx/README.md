# NeolyxOS C++ SDK (sdk/cxx)

C++20 programs for NeolyxOS: the C++ standard library (libstdc++ 15 headers
configured for NeolyxOS) and libnxcxx, the runtime pieces those headers
leave out of line, on nxlibc (`sdk/libc`).

The full contract (flags, link, threads, window protocol, gaps) is
`docs/ZEPRA_SUPPORT.md`. This file is the quick reference.

## Build a program

Needs g++ 15 (`g++` when it is version 15, else `g++-15` on PATH).

```make
include $(NEOLYX_ROOT)/sdk/cxx/nxcxx.mk

app: app.o nxcxx-libs
	$(LD) $(NXCXX_LDFLAGS) -o $@ $(NXCXX_CRT0) app.o $(NXCXX_LIBS)
%.o: %.cc
	$(CXX) $(NXCXX_CXXFLAGS) -O2 -c $< -o $@
```

`examples/hello_window` (`/apps/cxxhello` on the image) is the reference:
a window through libnxwindow, a `std::thread` render pool, keyboard and
pointer input, and the runtime self-test.

| Variable | Meaning |
| --- | --- |
| `NXCXX_CXXFLAGS` | `-std=c++20`, no exceptions, no RTTI, no AVX, `__linux__` undefined, NeolyxOS target headers then libstdc++ then nxlibc |
| `NXCXX_CFLAGS` | nxlibc's C flags, for C files in the same program |
| `NXCXX_LDFLAGS` | `-nostdlib -static -no-pie -T sdk/libc/crt/nxapp.ld` |
| `NXCXX_CRT0` | nxlibc's `crt0.o`; link it first |
| `NXCXX_LIBS` | `libnxcxx.a`, `libnxc.a`, libgcc, as a group; link them last |
| `NXCXX_AVAILABLE` | 1 when a g++ 15 was found (with `NXCXX_OPTIONAL=1` a missing one is not an error) |
| `nxcxx-libs` | target that builds nxlibc and libnxcxx |

## What works

Containers, strings, algorithms, smart pointers, `function`, `optional`,
`variant`, `chrono`, `std::thread`, the mutexes, `condition_variable`,
`call_once`, `shared_mutex`, atomics, static constructors and destructors,
thread-safe function-local statics, every `operator new`/`delete` form.
Threads are cooperative until NeolyxOS has kernel threads
(`sdk/libc/include/nx/thread.h`).

Not yet: exceptions, RTTI, `thread_local` (the link stops with a message),
iostreams and the other compiled parts of libstdc++, wide characters, most
C99 and all `long double` math. Where the library would throw, it logs
`[C++] fatal: ...` and aborts.

## Layout

```
nxcxx.mk                 make include (flags, libraries, compiler check)
Makefile                 builds build/libnxcxx.a; `make check` = symbol check
include/bits/            NeolyxOS target configuration for libstdc++:
  c++config.h              the compiler's, corrected for nxlibc (part generated)
  gthr-default.h           libstdc++ threads -> nx/thread.h
  os_defines.h, c++locale.h, ctype_base.h, messages_members.h
include/stdint.h         <stdint.h> for hosted C++
src/                     libnxcxx: new/delete, C++ ABI, throw reporters,
                         hashing, red-black tree, thread, condition_variable,
                         call_once, clocks
tools/gen_have_list.sh   regenerate the _GLIBCXX_HAVE_* corrections
tools/gen_primes.py      regenerate src/primes.inc (unordered_* bucket counts)
examples/hello_window/   cxxhello
```

## Tests

`make -C sdk/libc check-host` runs `tests/host/cxx_runtime_test.cc` (72
checks) and `tests/host/cxx_rbtree_test.cc` (804 checks) on the host through
nxlibc's syscall shim; they are skipped with a message when there is no
g++ 15. In QEMU: `scripts/qemu_run.sh --run cxxhello:120 --input "..."`
(the exact line is in `scripts/regression.sh`).
