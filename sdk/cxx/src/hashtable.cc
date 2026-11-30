/*
 * NeolyxOS C++ runtime (libnxcxx) - hashing support for libstdc++:
 * std::_Hash_bytes, std::_Fnv_hash_bytes and the bucket policy of
 * std::unordered_{map,set,multimap,multiset}.
 *
 * The functions are the out-of-line members the libstdc++ headers
 * declare. The policy follows libstdc++'s documented behaviour (load
 * factor kept under max_load_factor, at least 11 buckets once elements are
 * inserted, buckets at least double on growth, prime bucket counts); the
 * prime table is NeolyxOS's own (tools/gen_primes.py).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <bits/functional_hash.h>
#include <bits/hashtable_policy.h>
#include <algorithm>
#include <cstring>
#include <cstdint>

namespace {

const unsigned long g_primes[] = {
#include "primes.inc"
};
constexpr std::size_t g_n_primes = sizeof(g_primes) / sizeof(g_primes[0]);

inline std::uint64_t load64(const unsigned char *p) {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));     // unaligned-safe
    return v;
}

inline std::uint64_t shift_mix(std::uint64_t v) {
    return v ^ (v >> 47);
}

} // namespace

namespace std _GLIBCXX_VISIBILITY(default) {
_GLIBCXX_BEGIN_NAMESPACE_VERSION

// MurmurHash64A (64-bit size_t): fast, good distribution, deterministic.
size_t _Hash_bytes(const void *ptr, size_t len, size_t seed) {
    static_assert(sizeof(size_t) == 8, "64-bit only");
    const std::uint64_t mul = (std::uint64_t(0xc6a4a793u) << 32) + 0x5bd1e995u;
    const unsigned char *buf = static_cast<const unsigned char *>(ptr);
    const size_t len_aligned = len & ~size_t(7);
    const unsigned char *end = buf + len_aligned;
    std::uint64_t hash = seed ^ (len * mul);
    for (const unsigned char *p = buf; p != end; p += 8) {
        const std::uint64_t data = shift_mix(load64(p) * mul) * mul;
        hash ^= data;
        hash *= mul;
    }
    if ((len & 7) != 0) {
        std::uint64_t data = 0;
        for (size_t i = len & 7; i > 0; i--) data = (data << 8) + static_cast<unsigned char>(end[i - 1]);
        hash ^= data;
        hash *= mul;
    }
    hash = shift_mix(hash) * mul;
    hash = shift_mix(hash);
    return hash;
}

// FNV-1a, 64-bit
size_t _Fnv_hash_bytes(const void *ptr, size_t len, size_t hash) {
    const unsigned char *p = static_cast<const unsigned char *>(ptr);
    for (size_t i = 0; i < len; i++) {
        hash ^= p[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

namespace __detail {

size_t _Prime_rehash_policy::_M_next_bkt(size_t n) const {
    // Small counts: the smallest prime >= n, quickly
    static const unsigned char fast_bkt[] = { 2, 2, 2, 3, 5, 5, 7, 7, 11, 11, 11, 11, 13, 13 };
    if (n < sizeof(fast_bkt)) {
        if (n == 0) {
            // First use with no hint: allocate nothing yet; the next insert
            // rehashes (_M_next_resize stays 0)
            return 1;
        }
        _M_next_resize = static_cast<size_t>(__builtin_floor(fast_bkt[n] * static_cast<double>(_M_max_load_factor)));
        return fast_bkt[n];
    }
    // The last prime is the answer for everything above the one before it
    const unsigned long *last = g_primes + g_n_primes - 1;
    const unsigned long *next = std::lower_bound(g_primes, last, n);
    if (next == last) {
        // Largest bucket count reached: never ask to grow again
        _M_next_resize = size_t(-1);
    } else {
        _M_next_resize = static_cast<size_t>(__builtin_floor(*next * static_cast<double>(_M_max_load_factor)));
    }
    return *next;
}

std::pair<bool, size_t>
_Prime_rehash_policy::_M_need_rehash(size_t n_bkt, size_t n_elt, size_t n_ins) const {
    if (n_elt + n_ins <= _M_next_resize) return { false, 0 };
    // _M_next_resize 0: nothing allocated yet; start with at least 11 buckets
    double min_bkts = static_cast<double>(std::max<size_t>(n_elt + n_ins, _M_next_resize ? 0 : 11))
                      / static_cast<double>(_M_max_load_factor);
    if (min_bkts >= static_cast<double>(n_bkt)) {
        size_t want = std::max<size_t>(static_cast<size_t>(__builtin_floor(min_bkts)) + 1,
                                       n_bkt * _S_growth_factor);
        return { true, _M_next_bkt(want) };
    }
    _M_next_resize = static_cast<size_t>(__builtin_floor(n_bkt * static_cast<double>(_M_max_load_factor)));
    return { false, 0 };
}

} // namespace __detail

_GLIBCXX_END_NAMESPACE_VERSION
} // namespace std
