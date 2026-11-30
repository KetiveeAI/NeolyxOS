/*
 * NeolyxOS C++ runtime - libstdc++ configuration for the NeolyxOS target.
 *
 * libstdc++'s generated bits/c++config.h describes the C library and
 * operating system the headers run on. The compiler's own copy describes
 * glibc. This wrapper includes it (for the compiler-version parts:
 * namespaces, attributes, ABI tags) and then corrects every platform macro
 * that differs on NeolyxOS with nxlibc. Each change below is deliberate;
 * docs/ZEPRA_SUPPORT.md lists the resulting C++ library surface.
 *
 * The SDK requires libstdc++ headers from GCC 15 (sdk/cxx/nxcxx.mk checks
 * the compiler major version); the out-of-line parts the headers need
 * (std::thread, condition_variable, clocks, hashing, error reporting) are
 * NeolyxOS code in sdk/cxx/src.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef _NXCXX_CXX_CONFIG_H
#define _NXCXX_CXX_CONFIG_H 1

#include_next <bits/c++config.h>

#ifndef __NEOLYXOS__
# define __NEOLYXOS__ 1
#endif

/* ---- Templates ----
 * There is no prebuilt libstdc++ for NeolyxOS holding the explicit
 * instantiations (std::string, iostreams), so every template is
 * instantiated where it is used. */
#undef _GLIBCXX_EXTERN_TEMPLATE
#define _GLIBCXX_EXTERN_TEMPLATE 0

/* ---- Threads ----
 * Threads are nx/thread.h (bits/gthr-default.h). There is no ELF TLS
 * segment: thread_local is built with -femulated-tls. No futex, no POSIX
 * clock-aware waits: timed waits go through the system clock.
 * _GLIBCXX_USE_SCHED_YIELD stays defined: it makes this_thread::yield()
 * call __gthread_yield (nxthread_yield), not sched_yield. */
#undef _GLIBCXX_HAVE_TLS
#undef _GLIBCXX_HAVE_LINUX_FUTEX
#undef _GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT
#undef _GLIBCXX_USE_PTHREAD_MUTEX_CLOCKLOCK
#undef _GLIBCXX_USE_PTHREAD_RWLOCK_CLOCKLOCK
#undef _GLIBCXX_USE_PTHREAD_RWLOCK_T
#undef _GLIBCXX_USE_PTHREADS_NUM_PROCESSORS_NP
#undef _GLIBCXX_USE_NANOSLEEP
#undef _GLIBCXX_USE_GET_NPROCS
#undef _GLIBCXX_USE_SC_NPROCESSORS_ONLN
#undef _GLIBCXX_USE_SC_NPROC_ONLN
#undef _GLIBCXX_USE_SYSCTL_HW_NCPU
#undef _GLIBCXX_HAVE_SYS_SDT_H
#undef _GLIBCXX_HAVE_POSIX_SEMAPHORE
#undef _GLIBCXX_USE_POSIX_SEMAPHORE

/* ---- Clocks ----
 * steady_clock and system_clock are implemented in libnxcxx on nxlibc's
 * clocks (src/chrono.cc), not on clock_gettime. */
#undef _GLIBCXX_USE_CLOCK_MONOTONIC
#undef _GLIBCXX_USE_CLOCK_REALTIME
#undef _GLIBCXX_USE_CLOCK_GETTIME_SYSCALL
#undef _GLIBCXX_USE_GETTIMEOFDAY

/* ---- C library ----
 * nxlibc has no wide characters, locales, <fenv.h>, <complex.h> or
 * <uchar.h> yet. */
#undef _GLIBCXX_USE_WCHAR_T
/* <wchar.h> exists but only declares mbstate_t, wint_t and WEOF */
#undef _GLIBCXX_HAVE_WCTYPE_H
#undef _GLIBCXX_HAVE_UCHAR_H
#undef _GLIBCXX_USE_UCHAR_C8RTOMB_MBRTOC8_CXX20
#undef _GLIBCXX_USE_UCHAR_C8RTOMB_MBRTOC8_FCHAR8_T
#undef _GLIBCXX_USE_C11_UCHAR_CXX11
#undef _GLIBCXX_HAVE_LOCALE_H
#undef _GLIBCXX_HAVE_USELOCALE
#undef _GLIBCXX_HAVE_FENV_H
#undef _GLIBCXX_USE_C99_FENV_TR1
#undef _GLIBCXX_HAVE_COMPLEX_H
#undef _GLIBCXX_USE_C99_COMPLEX
#undef _GLIBCXX_USE_C99_COMPLEX_TR1
#undef _GLIBCXX11_USE_C99_COMPLEX
#undef _GLIBCXX98_USE_C99_COMPLEX
#undef _GLIBCXX11_USE_C99_WCHAR
#undef _GLIBCXX98_USE_C99_WCHAR
#undef _GLIBCXX_USE_C99_WCHAR
#undef _GLIBCXX_HAVE_FLOAT128_MATH
#undef _GLIBCXX_USE_FLOAT128
#undef _GLIBCXX_HAVE_GETS
#undef _GLIBCXX_HAVE_TIMESPEC_GET_UTC_ONLY
#undef _GLIBCXX_USE_STD_SPEC_FUNCS
#undef _GLIBCXX_HAVE_STRUCT_DIRENT_D_TYPE
#undef _GLIBCXX_HAVE_SYS_TYPES_H
#undef _GLIBCXX_HAVE_UNISTD_H
#undef _GLIBCXX_HAVE_POLL
#undef _GLIBCXX_HAVE_SYS_STAT_H
#undef _GLIBCXX_USE_DEV_RANDOM
#undef _GLIBCXX_USE_RANDOM_TR1
#undef _GLIBCXX_HAVE_ARC4RANDOM
#undef _GLIBCXX_HAVE_GETENTROPY
#undef _GLIBCXX_USE_CRT_RAND_S
#undef _GLIBCXX_HAVE_SECURE_GETENV
#undef _GLIBCXX_MAY_HAVE___CXA_THREAD_ATEXIT_IMPL
#undef _GLIBCXX_HAVE___CXA_THREAD_ATEXIT_IMPL
#undef _GLIBCXX_HAVE___CXA_THREAD_ATEXIT

/* struct tm has no tm_zone/tm_gmtoff (time is UTC only) */
#undef _GLIBCXX_HAVE_STRUCT_TM_TM_ZONE
#undef _GLIBCXX_USE_STRUCT_TM_TM_ZONE
/* No tmpnam/tmpfile, no multibyte conversions (mblen, mbtowc, ...) */
#undef _GLIBCXX_USE_TMPNAM
/* nxlibc lacks most C99 <math.h> additions (acosh, erf, fma, rint, ...)
 * and every long double function: std:: does not offer them yet. */
#undef _GLIBCXX_USE_C99_MATH_TR1
#undef _GLIBCXX_USE_C99_MATH_FUNCS

/* GENERATED BEGIN (sdk/cxx/tools/gen_have_list.sh; do not edit by hand)
 * Every _GLIBCXX_HAVE_* the glibc configuration sets for a function or
 * header nxlibc does not have. Most matter only to the compiled library;
 * the long double math functions and C headers among them matter to
 * <cmath>, <cstdio> and friends. */
#undef _GLIBCXX_HAVE_ACOSL
#undef _GLIBCXX_HAVE_ARC4RANDOM
#undef _GLIBCXX_HAVE_ARPA_INET_H
#undef _GLIBCXX_HAVE_ASINL
#undef _GLIBCXX_HAVE_ATAN2L
#undef _GLIBCXX_HAVE_ATANL
#undef _GLIBCXX_HAVE_CEILL
#undef _GLIBCXX_HAVE_COMPLEX_H
#undef _GLIBCXX_HAVE_COSHL
#undef _GLIBCXX_HAVE_COSL
#undef _GLIBCXX_HAVE_DECL_STRNLEN
#undef _GLIBCXX_HAVE_DIRENT_H
#undef _GLIBCXX_HAVE_DIRFD
#undef _GLIBCXX_HAVE_DLFCN_H
#undef _GLIBCXX_HAVE_ENDIAN_H
#undef _GLIBCXX_HAVE_EXECINFO_H
#undef _GLIBCXX_HAVE_EXPL
#undef _GLIBCXX_HAVE_FABSL
#undef _GLIBCXX_HAVE_FCNTL_H
#undef _GLIBCXX_HAVE_FDOPENDIR
#undef _GLIBCXX_HAVE_FENV_H
#undef _GLIBCXX_HAVE_FINITE
#undef _GLIBCXX_HAVE_FINITEF
#undef _GLIBCXX_HAVE_FINITEL
#undef _GLIBCXX_HAVE_FLOORL
#undef _GLIBCXX_HAVE_FMODL
#undef _GLIBCXX_HAVE_FREXPL
#undef _GLIBCXX_HAVE_GETENTROPY
#undef _GLIBCXX_HAVE_GETIPINFO
#undef _GLIBCXX_HAVE_GETS
#undef _GLIBCXX_HAVE_HYPOTL
#undef _GLIBCXX_HAVE_ICONV
#undef _GLIBCXX_HAVE_ISINFF
#undef _GLIBCXX_HAVE_ISINFL
#undef _GLIBCXX_HAVE_ISNANF
#undef _GLIBCXX_HAVE_ISNANL
#undef _GLIBCXX_HAVE_ISWBLANK
#undef _GLIBCXX_HAVE_LC_MESSAGES
#undef _GLIBCXX_HAVE_LDEXPL
#undef _GLIBCXX_HAVE_LIBINTL_H
#undef _GLIBCXX_HAVE_LIMIT_AS
#undef _GLIBCXX_HAVE_LIMIT_DATA
#undef _GLIBCXX_HAVE_LIMIT_FSIZE
#undef _GLIBCXX_HAVE_LIMIT_RSS
#undef _GLIBCXX_HAVE_LINK_H
#undef _GLIBCXX_HAVE_LINUX_FUTEX
#undef _GLIBCXX_HAVE_LINUX_RANDOM_H
#undef _GLIBCXX_HAVE_LINUX_TYPES_H
#undef _GLIBCXX_HAVE_LOG10L
#undef _GLIBCXX_HAVE_LOGL
#undef _GLIBCXX_HAVE_LSEEK
#undef _GLIBCXX_HAVE_MEMALIGN
#undef _GLIBCXX_HAVE_MEMORY_H
#undef _GLIBCXX_HAVE_MODFL
#undef _GLIBCXX_HAVE_NETDB_H
#undef _GLIBCXX_HAVE_NETINET_IN_H
#undef _GLIBCXX_HAVE_NETINET_TCP_H
#undef _GLIBCXX_HAVE_OPENAT
#undef _GLIBCXX_HAVE_O_NONBLOCK
#undef _GLIBCXX_HAVE_POLL
#undef _GLIBCXX_HAVE_POLL_H
#undef _GLIBCXX_HAVE_POSIX_MEMALIGN
#undef _GLIBCXX_HAVE_POSIX_SEMAPHORE
#undef _GLIBCXX_HAVE_POWL
#undef _GLIBCXX_HAVE_READLINK
#undef _GLIBCXX_HAVE_SECURE_GETENV
#undef _GLIBCXX_HAVE_SETENV
#undef _GLIBCXX_HAVE_SINCOSL
#undef _GLIBCXX_HAVE_SINHL
#undef _GLIBCXX_HAVE_SINL
#undef _GLIBCXX_HAVE_SOCKATMARK
#undef _GLIBCXX_HAVE_SQRTL
#undef _GLIBCXX_HAVE_STACKTRACE
#undef _GLIBCXX_HAVE_STRERROR_L
#undef _GLIBCXX_HAVE_STRERROR_R
#undef _GLIBCXX_HAVE_STRINGS_H
#undef _GLIBCXX_HAVE_STRUCT_DIRENT_D_TYPE
#undef _GLIBCXX_HAVE_STRXFRM_L
#undef _GLIBCXX_HAVE_SYMLINK
#undef _GLIBCXX_HAVE_SYS_IOCTL_H
#undef _GLIBCXX_HAVE_SYS_IPC_H
#undef _GLIBCXX_HAVE_SYS_MMAN_H
#undef _GLIBCXX_HAVE_SYS_PARAM_H
#undef _GLIBCXX_HAVE_SYS_RESOURCE_H
#undef _GLIBCXX_HAVE_SYS_SDT_H
#undef _GLIBCXX_HAVE_SYS_SEM_H
#undef _GLIBCXX_HAVE_SYS_SOCKET_H
#undef _GLIBCXX_HAVE_SYS_STATVFS_H
#undef _GLIBCXX_HAVE_SYS_STAT_H
#undef _GLIBCXX_HAVE_SYS_SYSINFO_H
#undef _GLIBCXX_HAVE_SYS_TIME_H
#undef _GLIBCXX_HAVE_SYS_TYPES_H
#undef _GLIBCXX_HAVE_SYS_UIO_H
#undef _GLIBCXX_HAVE_S_ISREG
#undef _GLIBCXX_HAVE_TANHL
#undef _GLIBCXX_HAVE_TANL
#undef _GLIBCXX_HAVE_TGMATH_H
#undef _GLIBCXX_HAVE_TLS
#undef _GLIBCXX_HAVE_TRUNCATE
#undef _GLIBCXX_HAVE_UCHAR_H
#undef _GLIBCXX_HAVE_UNISTD_H
#undef _GLIBCXX_HAVE_UNLINKAT
#undef _GLIBCXX_HAVE_USELOCALE
#undef _GLIBCXX_HAVE_UTIME_H
#undef _GLIBCXX_HAVE_VFWSCANF
#undef _GLIBCXX_HAVE_VSWSCANF
#undef _GLIBCXX_HAVE_VWSCANF
#undef _GLIBCXX_HAVE_WCSTOF
#undef _GLIBCXX_HAVE_WCTYPE_H
#undef _GLIBCXX_HAVE_WRITEV
#undef _GLIBCXX_HAVE___CXA_THREAD_ATEXIT_IMPL
/* GENERATED END */

#endif /* _NXCXX_CXX_CONFIG_H */
