/*
 * NeolyxOS C++ runtime test (sdk/cxx): C++20 standard library on nxlibc.
 *
 * Built twice from this one file:
 *   - as a host test (tests/host/libc.mk): nxlibc's code with the Linux
 *     syscall shim (libc_host_sys.c), libnxcxx and the libstdc++ headers
 *     configured for NeolyxOS;
 *   - inside examples/cxx/hello_window as its self-test on NeolyxOS
 *     (cxx_selftest()), so the same checks run in QEMU.
 *
 * Covers: static constructors and destructors (init_array, __cxa_atexit),
 * function-local statics (guards, also from several threads), operator
 * new/delete including over-aligned types and nothrow, std::string,
 * std::vector, std::unordered_map / unordered_set at scale, std::map,
 * std::deque, std::function, std::shared_ptr / unique_ptr / weak_ptr,
 * std::optional / std::variant, <algorithm>, std::thread, std::mutex,
 * std::recursive_mutex, std::timed_mutex, std::condition_variable (notify
 * and timed wait), std::call_once, std::shared_mutex, std::atomic,
 * std::chrono clocks, std::this_thread::sleep_for / get_id / yield, and
 * std::hash.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace cxxtest {

int g_checks = 0;
int g_failed = 0;

#define CXX_CHECK(cond) do { \
    ::cxxtest::g_checks++; \
    if (!(cond)) { ::cxxtest::g_failed++; std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

// ---- static construction ----

int g_ctor_order = 0;
struct Ordered {
    int seen;
    Ordered() : seen(++g_ctor_order) {}
};
Ordered g_first;
Ordered g_second;
std::string g_static_string = "constructed before main";

struct CountsAlive {
    static int alive;
    CountsAlive() { alive++; }
    ~CountsAlive() { alive--; }
};
int CountsAlive::alive = 0;

void test_statics() {
    CXX_CHECK(g_first.seen == 1);
    CXX_CHECK(g_second.seen == 2);
    CXX_CHECK(g_static_string == "constructed before main");
    {
        CountsAlive a, b;
        CXX_CHECK(CountsAlive::alive == 2);
    }
    CXX_CHECK(CountsAlive::alive == 0);
}

// ---- function-local statics, also under threads ----

std::atomic<int> g_local_ctor_runs{0};
struct SlowInit {
    int value;
    SlowInit() : value(7) {
        g_local_ctor_runs++;
        std::this_thread::yield();      // other threads arrive meanwhile
        std::this_thread::yield();
    }
};

int read_local_static() {
    static SlowInit s;
    return s.value;
}

void test_local_statics() {
    std::vector<std::thread> ts;
    std::atomic<int> sum{0};
    for (int i = 0; i < 6; i++) ts.emplace_back([&] { sum += read_local_static(); });
    for (auto &t : ts) t.join();
    CXX_CHECK(sum == 42);
    CXX_CHECK(g_local_ctor_runs == 1);
}

// ---- allocation ----

struct alignas(64) Wide {
    unsigned char bytes[64];
};

void test_new_delete() {
    int *p = new int(5);
    CXX_CHECK(p && *p == 5);
    delete p;
    int *arr = new int[1000];
    for (int i = 0; i < 1000; i++) arr[i] = i;
    CXX_CHECK(arr[999] == 999);
    delete[] arr;
    Wide *w = new Wide;
    CXX_CHECK(reinterpret_cast<uintptr_t>(w) % 64 == 0);
    delete w;
    Wide *wa = new Wide[3];
    CXX_CHECK(reinterpret_cast<uintptr_t>(wa) % 64 == 0);
    delete[] wa;
    void *huge = ::operator new(static_cast<std::size_t>(1) << 40, std::nothrow);
    CXX_CHECK(huge == nullptr);
    auto up = std::make_unique<std::string>("unique");
    CXX_CHECK(*up == "unique");
}

// ---- containers and strings ----

void test_strings() {
    std::string s = "Hello";
    s += ", NeolyxOS";
    CXX_CHECK(s.size() == 15);
    CXX_CHECK(s.find("Neolyx") == 7);
    std::string big(100000, 'x');
    big.replace(10, 5, "abc");
    CXX_CHECK(big.size() == 99998);
    CXX_CHECK(std::to_string(-12345) == "-12345");
    CXX_CHECK(std::to_string(3.5).substr(0, 3) == "3.5");
    CXX_CHECK(std::stoi("  -77") == -77);
    std::string_view v = s;
    CXX_CHECK(v.substr(0, 5) == "Hello");
    std::string sso = "short";
    std::string moved = std::move(sso);
    CXX_CHECK(moved == "short");
    CXX_CHECK(std::hash<std::string>{}("abc") == std::hash<std::string>{}(std::string("abc")));
    CXX_CHECK(std::hash<std::string>{}("abc") != std::hash<std::string>{}("abd"));
}

void test_containers() {
    std::vector<int> v(10000);
    std::iota(v.begin(), v.end(), 0);
    std::reverse(v.begin(), v.end());
    std::sort(v.begin(), v.end());
    CXX_CHECK(v.front() == 0 && v.back() == 9999);
    CXX_CHECK(std::accumulate(v.begin(), v.end(), 0LL) == 49995000LL);

    std::unordered_map<std::string, int> m;
    for (int i = 0; i < 20000; i++) m["key" + std::to_string(i)] = i;
    CXX_CHECK(m.size() == 20000);
    CXX_CHECK(m.at("key12345") == 12345);
    CXX_CHECK(m.load_factor() <= m.max_load_factor());
    CXX_CHECK(m.bucket_count() >= 20000);
    for (int i = 0; i < 20000; i += 2) m.erase("key" + std::to_string(i));
    CXX_CHECK(m.size() == 10000);
    CXX_CHECK(m.find("key2") == m.end());
    CXX_CHECK(m.find("key3") != m.end());
    m.rehash(50000);
    CXX_CHECK(m.bucket_count() >= 50000 && m.at("key19999") == 19999);

    std::unordered_set<int> s;
    for (int i = 0; i < 1000; i++) s.insert(i * 7);
    CXX_CHECK(s.count(693) == 1 && s.count(694) == 0);

    std::map<int, std::string> ordered;
    ordered[3] = "c";
    ordered[1] = "a";
    ordered[2] = "b";
    std::string joined;
    for (auto &kv : ordered) joined += kv.second;
    CXX_CHECK(joined == "abc");

    std::deque<int> dq;
    for (int i = 0; i < 5000; i++) { dq.push_back(i); dq.push_front(-i); }
    CXX_CHECK(dq.size() == 10000 && dq.front() == -4999 && dq.back() == 4999);
}

void test_utilities() {
    std::function<int(int)> twice = [](int x) { return 2 * x; };
    CXX_CHECK(twice(21) == 42);
    int captured = 5;
    std::function<int()> big_capture = [captured, pad = std::string(100, 'p')] { return captured + (int)pad.size(); };
    CXX_CHECK(big_capture() == 105);

    auto sp = std::make_shared<std::vector<int>>(3, 9);
    std::weak_ptr<std::vector<int>> wp = sp;
    CXX_CHECK(sp.use_count() == 1 && !wp.expired());
    {
        auto sp2 = sp;
        CXX_CHECK(sp.use_count() == 2);
    }
    sp.reset();
    CXX_CHECK(wp.expired());

    std::optional<int> o;
    CXX_CHECK(!o.has_value());
    o = 4;
    CXX_CHECK(o.value_or(0) == 4);
    std::variant<int, std::string> var = std::string("text");
    CXX_CHECK(std::holds_alternative<std::string>(var));
    var = 10;
    CXX_CHECK(std::get<int>(var) == 10);
}

// ---- threads and synchronisation ----

void test_threads() {
    std::mutex mu;
    long total = 0;
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; t++) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 1000; i++) {
                std::lock_guard<std::mutex> lock(mu);
                total += t;
                if (i % 100 == 0) std::this_thread::yield();
            }
        });
    }
    for (auto &w : workers) {
        CXX_CHECK(w.joinable());
        w.join();
    }
    CXX_CHECK(total == 1000L * (0 + 1 + 2 + 3 + 4 + 5 + 6 + 7));

    std::thread::id main_id = std::this_thread::get_id();
    std::thread::id seen;
    std::thread t([&] { seen = std::this_thread::get_id(); });
    std::thread::id tid = t.get_id();
    t.join();
    CXX_CHECK(seen == tid && seen != main_id && main_id != std::thread::id());
    CXX_CHECK(std::thread::hardware_concurrency() >= 1);

    std::atomic<bool> detached_ran{false};
    std::thread d([&] { detached_ran = true; });
    d.detach();
    CXX_CHECK(!d.joinable());
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CXX_CHECK(detached_ran);

    std::recursive_mutex rm;
    rm.lock();
    CXX_CHECK(rm.try_lock());
    rm.unlock();
    rm.unlock();
}

void test_condition_variable() {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<int> queue;
    bool done = false;
    long consumed = 0;
    std::thread consumer([&] {
        std::unique_lock<std::mutex> lock(mu);
        for (;;) {
            cv.wait(lock, [&] { return !queue.empty() || done; });
            while (!queue.empty()) {
                consumed += queue.front();
                queue.pop_front();
            }
            if (done) break;
        }
    });
    for (int i = 1; i <= 500; i++) {
        {
            std::lock_guard<std::mutex> lock(mu);
            queue.push_back(i);
        }
        cv.notify_one();
        if (i % 50 == 0) std::this_thread::yield();
    }
    {
        std::lock_guard<std::mutex> lock(mu);
        done = true;
    }
    cv.notify_all();
    consumer.join();
    CXX_CHECK(consumed == 125250);

    // A timed wait that nobody signals times out after about the given time
    std::unique_lock<std::mutex> lock(mu);
    auto t0 = std::chrono::steady_clock::now();
    bool woke = cv.wait_for(lock, std::chrono::milliseconds(30), [] { return false; });
    auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CXX_CHECK(!woke);
    CXX_CHECK(waited >= 30 && waited < 1000);
}

void test_once_and_shared() {
    std::once_flag flag;
    int runs = 0;
    std::vector<std::thread> ts;
    for (int i = 0; i < 4; i++) ts.emplace_back([&] { std::call_once(flag, [&] { runs++; }); });
    for (auto &t : ts) t.join();
    CXX_CHECK(runs == 1);

    std::shared_mutex sm;
    int readers_inside = 0, max_readers = 0, value = 0;
    std::vector<std::thread> rs;
    for (int i = 0; i < 4; i++) {
        rs.emplace_back([&] {
            std::shared_lock<std::shared_mutex> lock(sm);
            readers_inside++;
            max_readers = std::max(max_readers, readers_inside);
            std::this_thread::yield();
            readers_inside--;
        });
    }
    rs.emplace_back([&] {
        std::unique_lock<std::shared_mutex> lock(sm);
        CXX_CHECK(readers_inside == 0);
        value = 1;
    });
    for (auto &t : rs) t.join();
    CXX_CHECK(value == 1);
    CXX_CHECK(max_readers >= 2);    // readers really share the lock

    std::timed_mutex tm;
    tm.lock();
    std::thread waiter([&] {
        auto t0 = std::chrono::steady_clock::now();
        bool got = tm.try_lock_for(std::chrono::milliseconds(20));
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CXX_CHECK(!got);
        CXX_CHECK(ms >= 20);
    });
    waiter.join();
    tm.unlock();
}

void test_chrono() {
    auto s0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    auto s1 = std::chrono::steady_clock::now();
    CXX_CHECK(s1 - s0 >= std::chrono::milliseconds(25));
    CXX_CHECK(std::chrono::steady_clock::is_steady);
    auto sys = std::chrono::system_clock::now();
    CXX_CHECK(sys.time_since_epoch().count() > 0);
    std::atomic<long> a{0};
    a.fetch_add(5);
    long expected = 5;
    CXX_CHECK(a.compare_exchange_strong(expected, 9) && a.load() == 9);
}

} // namespace cxxtest

// Runs every check; returns the number of failures.
int cxx_selftest() {
    using namespace cxxtest;
    test_statics();
    test_local_statics();
    test_new_delete();
    test_strings();
    test_containers();
    test_utilities();
    test_threads();
    test_condition_variable();
    test_once_and_shared();
    test_chrono();
    std::printf("[cxx_runtime] %d checks, %d failed: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    std::fflush(stdout);
    return g_failed;
}

#ifndef CXX_SELFTEST_NO_MAIN
int main() {
    return cxx_selftest() ? 1 : 0;
}
#endif
