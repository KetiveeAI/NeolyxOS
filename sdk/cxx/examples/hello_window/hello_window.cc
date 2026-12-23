/*
 * cxxhello - a C++20 "hello window" for NeolyxOS.
 *
 * The reference app for sdk/cxx (docs/ZEPRA_SUPPORT.md): what a large C++
 * GUI program such as the Zepra browser needs from NeolyxOS, in one file.
 *
 *   1. Runs the C++ runtime self-test (tests/host/cxx_runtime_test.cc,
 *      linked in as cxx_selftest()): containers, strings, threads, mutexes,
 *      condition variables, call_once, shared_mutex, clocks.
 *   2. Opens a resizable window through libnxwindow (window protocol 1.1)
 *      and draws it in XRGB8888 with a pool of std::thread workers that
 *      share the rows of each frame (std::mutex + std::condition_variable).
 *   3. Shows typed text, key and pointer counts (kept in a
 *      std::unordered_map<std::string, int>) and a marker at the pointer.
 *   4. Redraws at the new size after CONFIGURE, ends on CLOSE.
 *
 * Serial log lines start with "[CXXHELLO]". The checks pass when the
 * self-test passed, a frame was presented, at least three keys were typed
 * and the pointer button was pressed inside the window. When the window is
 * then closed, the process exits and a static destructor prints
 * "[CXXHELLO] RESULT: PASS" (or FAIL). The QEMU test
 * (scripts/qemu_run.sh --input) injects the keys and clicks, including the
 * click on the close button.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nxwindow.h"

int cxx_selftest();     // tests/host/cxx_runtime_test.cc

namespace {

// ---- static objects: constructed by .init_array, destroyed by exit() ----

// Set when everything the app checks has worked (see check_result)
bool g_checks_passed = false;

// The test result is printed from a static destructor, so a PASS also
// proves that the window closed, main returned and exit() ran the C++
// static destructors (__cxa_atexit).
struct ExitReporter {
    ~ExitReporter() {
        std::printf("[CXXHELLO] static destructors ran\n");
        std::printf("[CXXHELLO] RESULT: %s\n", g_checks_passed ? "PASS" : "FAIL (window closed before every check passed)");
    }
};
ExitReporter g_exit_reporter;

// ---- a 5x7 bitmap font: ' ' to 'Z' (lower case is drawn as upper case) ----

const uint8_t kFont[][7] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x04,0x04,0x04,0x04,0x04,0x00,0x04}, // !
    {0x0A,0x0A,0x00,0x00,0x00,0x00,0x00}, // "
    {0x0A,0x1F,0x0A,0x0A,0x0A,0x1F,0x0A}, // #
    {0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04}, // $
    {0x18,0x19,0x02,0x04,0x08,0x13,0x03}, // %
    {0x08,0x14,0x14,0x08,0x15,0x12,0x0D}, // &
    {0x04,0x04,0x00,0x00,0x00,0x00,0x00}, // '
    {0x02,0x04,0x08,0x08,0x08,0x04,0x02}, // (
    {0x08,0x04,0x02,0x02,0x02,0x04,0x08}, // )
    {0x00,0x04,0x15,0x0E,0x15,0x04,0x00}, // *
    {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}, // +
    {0x00,0x00,0x00,0x00,0x04,0x04,0x08}, // ,
    {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}, // -
    {0x00,0x00,0x00,0x00,0x00,0x00,0x04}, // .
    {0x00,0x01,0x02,0x04,0x08,0x10,0x00}, // /
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, // 0
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, // 1
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, // 2
    {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}, // 3
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, // 4
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, // 5
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, // 6
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, // 7
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, // 8
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, // 9
    {0x00,0x00,0x04,0x00,0x00,0x04,0x00}, // :
    {0x00,0x00,0x04,0x00,0x04,0x04,0x08}, // ;
    {0x02,0x04,0x08,0x10,0x08,0x04,0x02}, // <
    {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}, // =
    {0x08,0x04,0x02,0x01,0x02,0x04,0x08}, // >
    {0x0E,0x11,0x01,0x02,0x04,0x00,0x04}, // ?
    {0x0E,0x11,0x17,0x15,0x17,0x10,0x0E}, // @
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, // A
    {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, // B
    {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, // C
    {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}, // D
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, // E
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, // F
    {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, // G
    {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, // H
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, // I
    {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}, // J
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, // K
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, // L
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, // M
    {0x11,0x11,0x19,0x15,0x13,0x11,0x11}, // N
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, // O
    {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, // P
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, // Q
    {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, // R
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, // S
    {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, // T
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, // U
    {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, // V
    {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, // W
    {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, // X
    {0x11,0x11,0x11,0x0A,0x04,0x04,0x04}, // Y
    {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, // Z
};

// ---- drawing into the window's XRGB8888 buffer ----

class Canvas {
public:
    explicit Canvas(const nxw_frame_t &f)
        : px_(f.pixels), w_(f.width), h_(f.height), stride_(f.stride / 4) {}

    uint32_t width() const { return w_; }
    uint32_t height() const { return h_; }
    uint32_t *row(uint32_t y) const { return px_ + static_cast<size_t>(y) * stride_; }

    void fill(int x, int y, int w, int h, uint32_t color) const {
        int x0 = std::max(x, 0), y0 = std::max(y, 0);
        int x1 = std::min<int>(x + w, static_cast<int>(w_));
        int y1 = std::min<int>(y + h, static_cast<int>(h_));
        for (int yy = y0; yy < y1; yy++) {
            uint32_t *r = row(static_cast<uint32_t>(yy));
            std::fill(r + x0, r + std::max(x0, x1), color);
        }
    }

    // Draws text with the 5x7 font, scale pixels per font pixel
    void text(int x, int y, const std::string &s, uint32_t color, int scale) const {
        for (char ch : s) {
            unsigned char c = static_cast<unsigned char>(ch);
            if (c >= 'a' && c <= 'z') c = static_cast<unsigned char>(c - 'a' + 'A');
            if (c < ' ' || c > 'Z') c = '?';
            const uint8_t *g = kFont[c - ' '];
            for (int gy = 0; gy < 7; gy++) {
                for (int gx = 0; gx < 5; gx++) {
                    if (g[gy] & (0x10 >> gx)) fill(x + gx * scale, y + gy * scale, scale, scale, color);
                }
            }
            x += 6 * scale;
        }
    }

private:
    uint32_t *px_;
    uint32_t w_, h_, stride_;
};

// ---- a pool of std::thread workers that share the rows of a frame ----

class RowPool {
public:
    explicit RowPool(unsigned n) {
        for (unsigned i = 0; i < n; i++) workers_.emplace_back([this, i] { work(i); });
    }

    ~RowPool() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            quit_ = true;
        }
        start_.notify_all();
        for (auto &t : workers_) t.join();
    }

    RowPool(const RowPool &) = delete;
    RowPool &operator=(const RowPool &) = delete;

    // Runs job(y) for every row 0..rows-1 on the workers; returns when done
    void run(uint32_t rows, std::function<void(uint32_t)> job) {
        std::unique_lock<std::mutex> lock(mu_);
        job_ = std::move(job);
        rows_ = rows;
        next_row_ = 0;
        busy_ = static_cast<unsigned>(workers_.size());
        generation_++;
        start_.notify_all();
        done_.wait(lock, [this] { return busy_ == 0; });
        job_ = nullptr;
    }

    std::size_t size() const { return workers_.size(); }
    uint64_t rows_by_worker(unsigned i) const { return i < kMaxWorkers ? rows_done_[i].load() : 0; }

    static constexpr unsigned kMaxWorkers = 8;

private:
    void work(unsigned index) {
        uint64_t seen = 0;
        std::unique_lock<std::mutex> lock(mu_);
        for (;;) {
            start_.wait(lock, [&] { return quit_ || generation_ != seen; });
            if (quit_) return;
            seen = generation_;
            // Take bands of rows until the frame is covered
            for (;;) {
                if (next_row_ >= rows_) break;
                uint32_t y0 = next_row_;
                uint32_t y1 = std::min<uint32_t>(rows_, y0 + 16);
                next_row_ = y1;
                lock.unlock();
                for (uint32_t y = y0; y < y1; y++) job_(y);
                if (index < kMaxWorkers) rows_done_[index] += y1 - y0;
                std::this_thread::yield();      // let the other workers take bands
                lock.lock();
            }
            if (--busy_ == 0) done_.notify_one();
        }
    }

    std::vector<std::thread> workers_;
    std::mutex mu_;
    std::condition_variable start_, done_;
    std::function<void(uint32_t)> job_;
    uint32_t rows_ = 0, next_row_ = 0;
    unsigned busy_ = 0;
    uint64_t generation_ = 0;
    bool quit_ = false;
    std::atomic<uint64_t> rows_done_[kMaxWorkers] {};
};

// ---- the app ----

class HelloApp {
public:
    explicit HelloApp(bool selftest_ok) : selftest_ok_(selftest_ok), pool_(4) {}

    int run() {
        nxw_display_info_t info {};
        int rc = nxw_connect(&info);
        if (rc < 0) {
            std::printf("[CXXHELLO] FAIL: nxw_connect returned %d\n", rc);
            return 1;
        }
        // Centre the window so the pointer (at the screen centre after
        // boot) starts inside it.
        const uint32_t w = std::min<uint32_t>(560, info.screen_w - 40);
        const uint32_t h = std::min<uint32_t>(360, info.screen_h - 80);
        nxw_window_desc_t desc {};
        desc.title = "C++ Hello";
        desc.width = w;
        desc.height = h;
        desc.x = static_cast<int32_t>(info.screen_w / 2 - w / 2);
        desc.y = static_cast<int32_t>(info.screen_h / 2 - h / 2) - 20;
        desc.flags = NXW_WIN_RESIZABLE;
        rc = nxw_window_create(&desc, &win_);
        if (rc < 0) {
            std::printf("[CXXHELLO] FAIL: nxw_window_create returned %d\n", rc);
            nxw_disconnect();
            return 1;
        }
        std::printf("[CXXHELLO] window %ux%u open on a %ux%u screen (protocol %u.%u), %zu render threads\n",
                    w, h, info.screen_w, info.screen_h, info.proto_major, info.proto_minor, pool_.size());

        bool running = true;
        while (running) {
            if (dirty_ && !frame_busy_) draw();
            nxw_event_t ev;
            rc = nxw_wait_event(&ev, 30);
            while (rc == 1) {
                running = handle(ev) && running;
                rc = nxw_poll_event(&ev);
            }
            if (rc < 0) {
                std::printf("[CXXHELLO] connection lost (%d)\n", rc);
                running = false;
            }
            std::this_thread::yield();
        }
        if (win_) {
            rc = nxw_window_destroy(win_);
            if (rc < 0) std::printf("[CXXHELLO] nxw_window_destroy failed (%d)\n", rc);
        }
        nxw_disconnect();
        std::printf("[CXXHELLO] closed: %d keys, %d clicks, %d frames, typed \"%s\"\n",
                    counts_["key"], counts_["click"], counts_["frame"], typed_.c_str());
        return 0;
    }

private:
    bool handle(const nxw_event_t &ev) {
        switch (ev.type) {
        case NXW_EV_CONFIGURE:
            counts_["configure"]++;
            std::printf("[CXXHELLO] configure %ux%u state 0x%x\n", ev.configure.width, ev.configure.height,
                        ev.configure.state);
            if (!ready_logged_ && (ev.configure.state & NXW_STATE_ACTIVE)) {
                ready_logged_ = true;
                std::printf("[CXXHELLO] ready for input\n");
            }
            dirty_ = true;
            break;
        case NXW_EV_FRAME:
            frame_busy_ = false;
            if (counts_["frame"]++ == 0) std::printf("[CXXHELLO] first frame on screen\n");
            if (!ready_logged_) {
                ready_logged_ = true;
                std::printf("[CXXHELLO] ready for input\n");
            }
            break;
        case NXW_EV_KEY:
            if (ev.key.pressed) {
                counts_["key"]++;
                char c = static_cast<char>(ev.key.ascii);
                if (c == '\b') {
                    if (!typed_.empty()) typed_.pop_back();
                } else if (c >= ' ' && c <= '~') {
                    typed_ += c;
                    if (typed_.size() > 40) typed_.erase(0, typed_.size() - 40);
                }
                std::printf("[CXXHELLO] key scancode %u ascii %u ('%c')\n", ev.key.scancode, ev.key.ascii,
                            (c >= ' ' && c <= '~') ? c : '.');
                dirty_ = true;
            }
            break;
        case NXW_EV_POINTER:
            if (ev.pointer.kind == NXW_PTR_MOTION || ev.pointer.kind == NXW_PTR_ENTER) {
                if (counts_["move"]++ == 0) std::printf("[CXXHELLO] pointer inside at %d,%d\n", ev.pointer.x, ev.pointer.y);
                ptr_x_ = ev.pointer.x;
                ptr_y_ = ev.pointer.y;
                dirty_ = true;
            } else if (ev.pointer.kind == NXW_PTR_BUTTON) {
                if (ev.pointer.buttons & NXW_BUTTON_LEFT) {
                    counts_["click"]++;
                    std::printf("[CXXHELLO] click at %d,%d\n", ev.pointer.x, ev.pointer.y);
                }
                ptr_x_ = ev.pointer.x;
                ptr_y_ = ev.pointer.y;
                dirty_ = true;
            } else if (ev.pointer.kind == NXW_PTR_LEAVE) {
                ptr_x_ = ptr_y_ = -1;
                dirty_ = true;
            } else if (ev.pointer.kind == NXW_PTR_WHEEL) {
                counts_["wheel"] += ev.pointer.wheel;
                dirty_ = true;
            }
            break;
        case NXW_EV_CLOSE:
            std::printf("[CXXHELLO] close requested\n");
            return false;
        case NXW_EV_DISCONNECTED:
            std::printf("[CXXHELLO] window server went away\n");
            win_ = nullptr;
            return false;
        case NXW_EV_ERROR:
            std::printf("[CXXHELLO] server refused op %u: %d\n", ev.error.op, ev.error.code);
            break;
        default:
            break;
        }
        check_result();
        return true;
    }

    void check_result() {
        if (result_printed_) return;
        if (selftest_ok_ && counts_["frame"] > 0 && counts_["key"] >= 3 && counts_["click"] >= 1) {
            result_printed_ = true;
            g_checks_passed = true;
            std::printf("[CXXHELLO] window, render threads, keys and pointer all work; close the window to finish\n");
            dirty_ = true;
        }
    }

    void draw() {
        nxw_frame_t f;
        int rc = nxw_frame_begin(win_, &f);
        if (rc == -NXW_EBUSY) return;
        if (rc < 0) {
            std::printf("[CXXHELLO] nxw_frame_begin failed (%d)\n", rc);
            dirty_ = false;
            return;
        }
        Canvas c(f);
        const uint32_t w = c.width(), h = c.height();
        const uint32_t tint = static_cast<uint32_t>(counts_["key"] * 23 + counts_["click"] * 61) & 0xFF;

        // Background gradient, rows shared out to the worker threads
        pool_.run(h, [&c, w, h, tint](uint32_t y) {
            uint32_t *r = c.row(y);
            const uint32_t g = 40 + (y * 120) / (h ? h : 1);
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t b = 90 + (x * 120) / (w ? w : 1);
                r[x] = ((tint / 3) << 16) | (g << 8) | b;
            }
        });

        // Text panel
        c.fill(16, 16, static_cast<int>(w) - 32, 132, 0x00101820);
        c.text(28, 28, "Hello from C++20 on NeolyxOS", 0x00FFFFFF, 2);
        c.text(28, 56, selftest_ok_ ? "runtime self-test: pass" : "runtime self-test: FAIL",
               selftest_ok_ ? 0x0080FF80 : 0x00FF6060, 2);
        c.text(28, 84, "keys " + std::to_string(counts_["key"]) + "  clicks " + std::to_string(counts_["click"]) +
                       "  frames " + std::to_string(counts_["frame"]), 0x00E0E0E0, 2);
        c.text(28, 112, "> " + typed_, 0x00FFE070, 2);
        c.fill(28 + 12 * static_cast<int>(typed_.size() + 2), 112, 10, 14, 0x00FFE070);   // text cursor
        if (result_printed_) c.text(28, static_cast<int>(h) - 30, "ALL CHECKS PASSED - CLOSE TO FINISH", 0x0080FF80, 2);

        // Pointer marker
        if (ptr_x_ >= 0 && ptr_y_ >= 0) {
            c.fill(ptr_x_ - 6, ptr_y_ - 1, 13, 3, 0x00FF4040);
            c.fill(ptr_x_ - 1, ptr_y_ - 6, 3, 13, 0x00FF4040);
        }

        rc = nxw_frame_commit(win_, nullptr, 0);
        if (rc < 0) {
            std::printf("[CXXHELLO] nxw_frame_commit failed (%d)\n", rc);
        } else {
            frame_busy_ = true;
        }
        dirty_ = false;
    }

    bool selftest_ok_;
    RowPool pool_;
    nxw_window_t *win_ = nullptr;
    std::unordered_map<std::string, int> counts_;
    std::string typed_;
    int ptr_x_ = -1, ptr_y_ = -1;
    bool dirty_ = true;
    bool frame_busy_ = false;
    bool ready_logged_ = false;
    bool result_printed_ = false;
};

} // namespace

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) std::printf("[CXXHELLO] argument %d: %s\n", i, argv[i]);
    std::printf("[CXXHELLO] C++ runtime self-test\n");
    const int failed = cxx_selftest();
    std::printf("[CXXHELLO] self-test %s (%d failed)\n", failed ? "FAILED" : "passed", failed);
    int rc;
    {
        HelloApp app(failed == 0);
        rc = app.run();
    }
    return rc;
}
