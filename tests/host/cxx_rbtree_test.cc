/*
 * NeolyxOS C++ runtime test: red-black tree primitives (sdk/cxx/src/tree.cc).
 *
 * Drives std::_Rb_tree (the tree behind std::map and std::set) with
 * 200,000 pseudo-random inserts and erases, unique and multi keys, and
 * after every 1,000 operations checks:
 *   - libstdc++'s own __rb_verify(): red nodes have black children, every
 *     path has the same black count, leftmost/rightmost are right;
 *   - in-order iteration (forwards and backwards) matches a sorted
 *     reference array of the same keys.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <bits/stl_tree.h>
#include <bits/stl_function.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <vector>

namespace {

int g_checks, g_failed;

#define RB_CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { g_failed++; std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

std::uint64_t g_rng = 0x9E3779B97F4A7C15ull;
unsigned next_rand() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return static_cast<unsigned>(g_rng >> 11);
}

using Tree = std::_Rb_tree<int, int, std::_Identity<int>, std::less<int>>;

bool matches(const Tree &t, const std::vector<int> &ref) {
    if (t.size() != ref.size()) return false;
    std::size_t i = 0;
    for (auto it = t.begin(); it != t.end(); ++it, ++i) {
        if (*it != ref[i]) return false;
    }
    i = ref.size();
    for (auto it = t.end(); it != t.begin();) {
        --it;
        if (*it != ref[--i]) return false;
    }
    return true;
}

void run(bool multi) {
    Tree t;
    std::vector<int> ref;
    for (int op = 1; op <= 200000; op++) {
        int key = static_cast<int>(next_rand() % 5000);
        bool insert = (next_rand() % 100) < (op < 100000 ? 60 : 40);
        if (insert) {
            if (multi) {
                t._M_insert_equal(key);
                ref.insert(std::upper_bound(ref.begin(), ref.end(), key), key);
            } else if (t._M_insert_unique(key).second) {
                ref.insert(std::lower_bound(ref.begin(), ref.end(), key), key);
            }
        } else {
            auto it = t.find(key);
            if (it != t.end()) {
                t.erase(it);
                ref.erase(std::lower_bound(ref.begin(), ref.end(), key));
            }
        }
        if (op % 1000 == 0) {
            RB_CHECK(t.__rb_verify());
            RB_CHECK(matches(t, ref));
        }
    }
    // Drain completely: the empty tree must still be valid
    while (!t.empty()) t.erase(t.begin());
    RB_CHECK(t.__rb_verify());
    RB_CHECK(t.begin() == t.end());
}

} // namespace

int main() {
    run(false);
    run(true);
    std::printf("[cxx_rbtree] %d checks, %d failed: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
