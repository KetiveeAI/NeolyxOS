/*
 * NeolyxOS - What the kernel does when the desktop process ends
 *
 * See include/core/desktop_supervisor.h.
 *
 * The kernel is not preemptible and this is a kernel thread, so nothing else
 * runs between two of its sleeps. That makes "is it down? no: sleep" safe,
 * and ending all apps in one pass complete: none can start another one.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "core/desktop_supervisor.h"
#include "core/acpi_power.h"
#include "core/boot_image.h"
#include "core/nx_cursor.h"
#include "core/process.h"
#include "core/restart_limit.h"
#include "drivers/pit.h"
#include "drivers/virtio_gpu.h"
#include "fs/sip.h"
#include "fs/vfs.h"
#include "mm/pmm.h"
#include "video/bootlog.h"

extern void serial_puts(const char *s);
extern int keyboard_get_event(uint8_t *scancode, uint8_t *ascii, uint8_t *pressed);
extern int mouse_get_event(int16_t *dx, int16_t *dy, int8_t *dz, uint8_t *buttons);
extern uint64_t g_framebuffer_addr;
extern uint32_t g_framebuffer_width, g_framebuffer_height, g_framebuffer_pitch;

#define TAG "[DESKTOPD] "

#define APPS_GRACE_MS   3000u   /* for apps to save and exit by themselves */
#define KEYS_QUIET_MS   1000u   /* no key for this long: typing has stopped */
#define KEYS_IGNORE_MS  3000u   /* but keys count again after this, whatever comes */
#define POLL_MS         20u
#define LOOK_MS         1000u   /* how often to look for a hang; woken when the desktop ends */
#define HANG_MS         10000u  /* it asks for input every 16 ms when all is well */
#define SCAN_R          0x13u
#define SCAN_S          0x1Fu
#define EXIT_ENDED      143     /* like the terminate request: 128 + 15 */

/* At most 78 characters: the text screen has 79 columns at 640 pixels */
#define TEXT_CLOSING    "The desktop stopped and is starting again. Apps are closing."
#define TEXT_KEEPS      "The desktop keeps stopping. Press R to restart the computer."
#define TEXT_KEEPS_S    "The desktop keeps stopping. Press R to restart, or S for NeolyxOS Rescue."
#define TEXT_RESCUE_KEEPS "NeolyxOS Rescue keeps stopping. Press R to restart the computer."
#define TEXT_RESCUE     "NeolyxOS Rescue is starting."
#define TEXT_CANNOT     "The desktop cannot start again. Press R to restart the computer."
#define TEXT_NOT_SAVED  "Some files could not be saved. Press R again to restart anyway."

static const process_t *g_desktop;      /* NULL once it has ended */
static process_t *g_thread;
static volatile int g_down;
static int g_exit_code;
static uint64_t g_down_at;
static restart_limit_t g_restarts;
static uint64_t g_asked_at;             /* last input.poll, or the start (clock_ms) */
static int g_hang_logged;

static void put_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    do { buf[--i] = (char)('0' + v % 10); v /= 10; } while (v && i > 0);
    serial_puts(&buf[i]);
}

static void log_num(const char *before, uint64_t v, const char *after) {
    serial_puts(TAG);
    serial_puts(before);
    put_dec(v);
    serial_puts(after);
    serial_puts("\n");
}

/*
 * Milliseconds from the CPU's cycle counter. The timer tick is no use for
 * measuring a hang: system calls run with interrupts off, so it falls behind
 * during a long disk write, by many seconds, and catches up later. Without a
 * calibrated counter it is all there is.
 */
static uint64_t clock_ms(void) {
    uint64_t per_ms = pit_tsc_per_ms();
    if (per_ms == 0) return pit_get_ticks();
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (((uint64_t)hi << 32) | lo) / per_ms;
}

/* How long the desktop has not asked for input */
static uint64_t gap_ms(void) {
    uint64_t now = clock_ms();
    return now > g_asked_at ? now - g_asked_at : 0;
}

/* The desktop is @desktop from now on; it has not run yet */
static void watch(const process_t *desktop) {
    g_desktop = desktop;
    g_asked_at = clock_ms();
    g_hang_logged = 0;
}

void desktop_supervisor_input_asked(const process_t *proc) {
    if (!proc || proc != g_desktop) return;
    uint64_t gap = gap_ms();
    /* Also when look_for_hang() had no chance to run: a kernel call is never
     * interrupted, so a long one is only known afterwards */
    if (gap >= HANG_MS) log_num("the desktop asks for input again after ", gap, " ms");
    g_asked_at = clock_ms();
    g_hang_logged = 0;
}

/* Only a line in the log. It may be slow and not hung, for example while it
 * installs a large app, so nothing is ended. */
static void look_for_hang(void) {
    if (!g_desktop || g_hang_logged) return;
    uint64_t gap = gap_ms();
    if (gap < HANG_MS) return;
    g_hang_logged = 1;
    log_num("WARNING: the desktop has not asked for input for ", gap, " ms");
}

void desktop_supervisor_process_ended(const process_t *proc, int exit_code) {
    if (!proc || proc != g_desktop) return;
    g_desktop = NULL;       /* the slot may be used again for another process */
    g_exit_code = exit_code;
    g_down_at = pit_get_ticks();
    g_down = 1;
    process_wake_sleeper(g_thread);
}

/*
 * One line of text on an otherwise empty screen. The last picture of the
 * desktop, which may show personal content, is gone after this.
 */
static void show_text(const char *text) {
    nx_cursor_hide();

    if (!g_framebuffer_addr || !g_framebuffer_width || !g_framebuffer_height ||
        (uint64_t)g_framebuffer_pitch < (uint64_t)g_framebuffer_width * 4u) {
        serial_puts(TAG "WARNING: no framebuffer, the text cannot be shown\n");
        return;
    }
    /* The text screen clears the picture itself, but it does nothing when it
     * was not given the framebuffer at start-up */
    for (uint32_t y = 0; y < g_framebuffer_height; y++) {
        volatile uint32_t *row = (volatile uint32_t *)(uintptr_t)
            (g_framebuffer_addr + (uint64_t)y * g_framebuffer_pitch);
        for (uint32_t x = 0; x < g_framebuffer_width; x++) row[x] = 0;
    }
    bootlog_show_summary(text, NULL, 0);

    /* With virtio-gpu the screen shows its own memory, not the framebuffer */
    uint32_t pitch = 0;
    uint8_t *target = virtio_gpu_display_target(&pitch);
    if (!target || (uint64_t)pitch < (uint64_t)g_framebuffer_width * 4u) return;
    for (uint32_t y = 0; y < g_framebuffer_height; y++) {
        const volatile uint32_t *from = (const volatile uint32_t *)(uintptr_t)
            (g_framebuffer_addr + (uint64_t)y * g_framebuffer_pitch);
        uint32_t *to = (uint32_t *)(void *)(target + (uint64_t)y * pitch);
        for (uint32_t x = 0; x < g_framebuffer_width; x++) to[x] = from[x];
    }
    virtio_gpu_bbox_t all;
    virtio_gpu_bbox_reset(&all);
    virtio_gpu_bbox_add(&all, 0, 0, g_framebuffer_width, g_framebuffer_height);
    /* On failure the driver goes back to the framebuffer and copies its
     * memory there: the same text (logged by the driver) */
    (void)virtio_gpu_display_flush(&all);
}

static int is_live_app(const process_t *p) {
    return p && (p->flags & PROC_FLAG_USER) &&
           p->state != PROC_STATE_ZOMBIE && p->state != PROC_STATE_DEAD;
}

static uint32_t count_apps(void) {
    uint32_t n = 0;
    for (uint32_t pid = 1; pid < MAX_PROCESSES; pid++) {
        if (is_live_app(process_get(pid))) n++;
    }
    return n;
}

/* Apps see that the window server is gone. Wait for them, then end the rest. */
static void close_apps(void) {
    uint32_t before = count_apps();
    while (count_apps() > 0 && pit_get_ticks() - g_down_at < APPS_GRACE_MS) {
        process_sleep(POLL_MS);
    }

    uint32_t ended = 0, failed = 0;
    for (uint32_t pid = 1; pid < MAX_PROCESSES; pid++) {
        process_t *p = process_get(pid);
        if (!is_live_app(p)) continue;
        if (process_end(p, EXIT_ENDED) == 0) ended++; else failed++;
    }
    log_num("apps running when the desktop ended: ", before, "");
    log_num("apps ended after the wait: ", ended, "");
    if (failed) log_num("ERROR: apps that could not be ended: ", failed, "");
}

/* Take all waiting input. Returns how many keys were pressed; *choice becomes
 * the first R, or S when @rescue is set, unless it already has a value. */
static uint32_t take_input(uint8_t *choice, int rescue) {
    uint8_t scancode, ascii, pressed, buttons;
    int16_t dx, dy;
    int8_t dz;
    uint32_t keys = 0;
    while (keyboard_get_event(&scancode, &ascii, &pressed) == 0) {
        if (!pressed) continue;
        keys++;
        if (choice && !*choice && (scancode == SCAN_R || (rescue && scancode == SCAN_S))) *choice = scancode;
    }
    while (mouse_get_event(&dx, &dy, &dz, &buttons) == 0) { }
    return keys;
}

/* Somebody may be typing: what was meant for a document must not end up in
 * the password field, and an "r" must not restart the computer. Nothing counts
 * until the keys were quiet for a moment. It also leaves time to read the text. */
static void ignore_typing(void) {
    uint64_t start = pit_get_ticks(), last = start;
    uint32_t dropped = 0;
    for (;;) {
        uint32_t n = take_input(NULL, 0);
        uint64_t now = pit_get_ticks();
        if (n) { dropped += n; last = now; }
        if (now - last >= KEYS_QUIET_MS || now - start >= KEYS_IGNORE_MS) break;
        process_sleep(POLL_MS);
    }
    log_num("keys ignored: ", dropped, "");
}

/* Returns SCAN_R, or SCAN_S when @rescue is set */
static uint8_t wait_for_choice(int rescue) {
    for (;;) {
        uint8_t choice = 0;
        (void)take_input(&choice, rescue);
        if (choice) return choice;
        process_sleep(POLL_MS);
    }
}

/* Only a key leaves this screen, never time: R restarts the computer and does
 * not return. Returns when S was pressed, which counts only with @rescue. */
static void stop_screen(const char *text, int rescue) {
    show_text(text);
    ignore_typing();
    serial_puts(rescue ? TAG "waiting for R or S\n" : TAG "waiting for R\n");
    if (wait_for_choice(rescue) == SCAN_S) {
        serial_puts(TAG "S pressed: NeolyxOS Rescue\n");
        return;
    }

    serial_puts(TAG "R pressed: saving files\n");
    if (vfs_sync_all(NULL) != VFS_OK) {
        serial_puts(TAG "ERROR: not everything could be saved; asking again\n");
        show_text(TEXT_NOT_SAVED);
        ignore_typing();
        (void)wait_for_choice(0);
    }
    serial_puts(TAG "restarting the computer\n");
    acpi_power_reset();     /* does not return */
}

/*
 * Start the desktop as at boot: same image, same rights, and in Rescue when
 * Rescue was chosen, but without opening the browser again by itself. Nothing
 * tells it that somebody was signed in; there is no such argument.
 * Returns 0, or -1 (logged).
 */
static int start_desktop(void) {
    const void *image = NULL;
    uint64_t size = 0;
    if (boot_desktop_image_check() != 0 || boot_desktop_image_get(&image, &size) != 0) return -1;

    const char *arg = boot_desktop_start_arg();
    if (arg) {
        boot_desktop_set_start(BOOT_DESKTOP_RESCUE);
        arg = boot_desktop_start_arg();
    }
    const char *argv[2] = { "desktop", arg };
    int32_t pid = process_spawn_image("desktop", image, size, arg ? 2 : 1, argv,
                                      PROC_FLAG_SYSTEM | PROC_FLAG_DETACHED);
    if (pid <= 0) {
        serial_puts(TAG "ERROR: the desktop process could not be created\n");
        return -1;
    }
    /* It has not run yet: this thread has not slept since */
    watch(process_get((uint32_t)pid));
    log_num("the desktop is started again, PID ", (uint64_t)pid, "");
    return 0;
}

/*
 * From here until the computer restarts this is NeolyxOS Rescue, as if chosen
 * with F2 at start-up: programs cannot get at personal files, and there is no
 * way back to the normal desktop. Only while no app runs.
 * Returns 0, or -1 (logged) when the files are not hidden; do not start then.
 */
static int enter_rescue(void) {
    boot_desktop_set_start(BOOT_DESKTOP_RESCUE);
    sip_set_rescue();
    if (sip_init() != 0 || sip_is_enabled() != SIP_ENABLED ||
        !(sip_get_protection("/Users") & SIP_PROT_SECRET) ||
        !(sip_get_protection("/home") & SIP_PROT_SECRET)) {
        serial_puts(TAG "ERROR: personal files are not hidden, Rescue is not started\n");
        return -1;
    }
    return 0;
}

/* The limit is reached. Returns when Rescue is to be started. */
static void too_many_restarts(void) {
    serial_puts(TAG "too many restarts in 5 minutes\n");
    if (boot_desktop_start_arg()) {
        stop_screen(TEXT_RESCUE_KEEPS, 0);
    } else if (count_apps() > 0) {      /* one could not be ended: it may hold personal files */
        stop_screen(TEXT_KEEPS, 0);
    } else {
        stop_screen(TEXT_KEEPS_S, 1);
    }
    if (enter_rescue() != 0) stop_screen(TEXT_CANNOT, 0);
    restart_limit_reset(&g_restarts);   /* Rescue gets its own 3 restarts */
    show_text(TEXT_RESCUE);
}

static void desktopd(void *arg) {
    (void)arg;
    for (;;) {
        while (!g_down) {
            look_for_hang();
            process_sleep(LOOK_MS);
        }
        g_down = 0;

        log_num("the desktop ended with code ", (uint64_t)(uint32_t)g_exit_code, "");
        show_text(TEXT_CLOSING);
        close_apps();
        ignore_typing();

        /* For bug reports and the test: it must not shrink from one restart
         * to the next */
        pmm_stats_t mem;
        pmm_get_stats(&mem);
        log_num("free memory pages: ", mem.free_pages, "");

        uint32_t n = restart_limit_allow(&g_restarts, pit_get_ticks());
        if (n == 0) {
            too_many_restarts();
        } else {
            log_num("restart in the last 5 minutes: number ", n, " of 3");
        }
        /* No Rescue here: it would be started from the same image */
        if (start_desktop() != 0) stop_screen(TEXT_CANNOT, 0);
    }
}

int desktop_supervisor_start(uint32_t pid) {
    const process_t *desktop = process_get(pid);
    if (!desktop) {
        serial_puts(TAG "ERROR: no desktop process to watch\n");
        return -1;
    }
    int32_t tid = process_create_thread("desktopd", desktopd, NULL);
    if (tid <= 0) {
        serial_puts(TAG "ERROR: no thread; a crash of the desktop will not be handled\n");
        return -1;
    }
    g_thread = process_get((uint32_t)tid);
    watch(desktop);
    log_num("watching the desktop, PID ", pid, "");
    return 0;
}
