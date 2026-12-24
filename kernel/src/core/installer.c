/*
 * NeolyxOS Installer - its screens. See core/installer.h.
 *
 * They are drawn by the kernel because there is no userspace yet when the
 * boot menu runs, with the boot menu's own page (bm_sheet). Nothing here
 * writes to a disk; core/install_core.h does, after ERASE was typed.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "core/installer.h"
#include "core/install_confirm.h"
#include "core/install_core.h"
#include "video/boot_menu.h"

extern void serial_puts(const char *s);
extern volatile uint32_t *framebuffer;
extern uint32_t fb_width, fb_height, fb_pitch;
extern uint8_t kbd_wait_key(void);

#define MAX_DISKS   8
#define TEXT_MAX    120
enum { KEY_ESC = 0x01, KEY_ENTER = 0x1C, KEY_UP = 0x48, KEY_DOWN = 0x50 };

static bm_t g_ui;
static install_disk_t g_disks[MAX_DISKS];
static char g_names[MAX_DISKS][TEXT_MAX];

/* ============ Text ============ */

static void add(char out[TEXT_MAX], const char *s) {
    int n = 0;
    while (out[n]) n++;
    /* A disk's model is what the disk says: only plain characters are shown */
    for (; *s && n < TEXT_MAX - 1; s++) out[n++] = *s >= ' ' && *s <= '~' ? *s : '?';
    out[n] = '\0';
}

static void add_number(char out[TEXT_MAX], uint64_t v) {
    char d[21];
    int i = 20;
    d[i] = '\0';
    do d[--i] = (char)('0' + v % 10); while (v /= 10);
    add(out, d + i);
}

/* "QEMU HARDDISK, 21 GB, port 1": sizes as they are printed on a disk */
static void name_disk(char out[TEXT_MAX], const install_disk_t *d) {
    out[0] = '\0';
    add(out, d->model[0] ? d->model : "Disk without a name");
    add(out, ", ");
    int gb = d->sectors >= 1953125;                     /* 10^9 / 512 */
    add_number(out, gb ? d->sectors / 1953125 : d->sectors * 512 / 1000000);
    add(out, gb ? " GB, port " : " MB, port ");
    add_number(out, (uint64_t)d->port);
}

/* ============ Pages ============ */

/* The next key press; releases and the 0xE0 of the arrow keys are none */
static uint8_t press(void) {
    uint8_t k;
    do k = kbd_wait_key(); while (k & 0x80);
    return k;
}

/* 1 for Enter, 0 for Esc */
static int page(const char *log, const char *title, const char *const *line, int lines, const char *hint) {
    bm_sheet_t s = { .title = title, .lines = lines, .chosen = -1, .percent = -1, .hint = hint };
    for (int i = 0; i < lines && i < BM_SHEET_LINES; i++) s.line[i] = line[i];
    serial_puts("[INSTALL] STATE: ");
    serial_puts(log);
    serial_puts("\n");
    bm_sheet(&g_ui, &s);
    for (;;) {
        uint8_t k = press();
        if (k == KEY_ENTER || k == KEY_ESC) return k == KEY_ENTER;
    }
}

static int failed(const char *why, int erased) {
    const char *line[] = { why, "", erased ? "The disk was erased and does not start. Nothing else was changed."
                                           : "No disk was changed." };
    serial_puts("[INSTALL] ERROR: ");
    serial_puts(why);
    serial_puts("\n");
    (void)page("Failed", "NeolyxOS was not installed", line, 3, "Enter: back to the menu");
    return -1;
}

/* The chosen disk, or -1 to go back. A disk that cannot be used stays in the
 * list, with the reason. */
static int choose_disk(int count, int at) {
    serial_puts("[INSTALL] STATE: Disk selection\n");
    for (;;) {
        const char *no = install_refusal(&g_disks[at]);
        bm_sheet_t s = { .title = "Choose a disk", .lines = count + 2, .chosen = at, .percent = -1,
                         .hint = "Up and Down: choose   Enter: continue   Esc: back" };
        for (int i = 0; i < count; i++) s.line[i] = g_names[i];
        s.line[count + 1] = no ? no : "Everything on this disk will be erased.";
        bm_sheet(&g_ui, &s);
        uint8_t k = press();
        if (k == KEY_UP && at > 0) at--;
        else if (k == KEY_DOWN && at < count - 1) at++;
        else if (k == KEY_ESC) return -1;
        else if (k == KEY_ENTER && !no) return at;
    }
}

static int confirmed(const char *disk) {
    install_confirm_t c;
    install_confirm_result_t r;
    install_confirm_init(&c);
    serial_puts("[INSTALL] STATE: Typed confirmation\n");
    do {
        char typed[TEXT_MAX] = "";
        add(typed, c.typed);
        add(typed, "_");
        bm_sheet_t s = { .title = "Erase this disk?", .lines = 5, .chosen = 4, .percent = -1,
                         .line = { disk, "", "Everything on it will be deleted. This cannot be undone.",
                                   "Type " INSTALL_CONFIRM_WORD " and press Enter to go on.", typed },
                         .hint = "Esc: back" };
        bm_sheet(&g_ui, &s);
        r = install_confirm_key(&c, kbd_wait_key());
    } while (r == INSTALL_CONFIRM_MORE);
    if (r == INSTALL_CONFIRM_YES) serial_puts("[INSTALL] Erasing was confirmed\n");
    return r == INSTALL_CONFIRM_YES;
}

typedef struct { const char *disk, *what; int percent; } shown_t;

static void show_progress(void *ctx, const char *what, int percent) {
    shown_t *p = ctx;
    if (p->what == what && p->percent == percent) return;
    p->what = what;
    p->percent = percent;
    char number[TEXT_MAX] = "";
    add_number(number, (uint64_t)percent);
    add(number, "%");
    bm_sheet_t s = { .title = "Installing NeolyxOS", .lines = 4, .chosen = -1, .percent = percent,
                     .line = { p->disk, "", what, number }, .hint = "Do not turn off the computer." };
    bm_sheet(&g_ui, &s);
}

/* ============ The way through ============ */

static int run(const install_plan_t *plan) {
    static const char *const WELCOME[] = {
        "This puts NeolyxOS on another disk of this computer.", "",
        "That disk is erased completely. Your accounts, files and settings",
        "are not copied: the new system starts with Setup." };
    int count = 0, at = 0;
    enum { P_WELCOME, P_DISK, P_SUMMARY, P_CONFIRM } where = P_WELCOME;
    for (;;) {
        if (where == P_WELCOME) {
            if (!page("Welcome", "Install NeolyxOS", WELCOME, 4, "Enter: continue   Esc: cancel")) {
                serial_puts("[INSTALL] Cancelled\n");
                return INSTALLER_CANCELLED;
            }
            count = install_find_disks(g_disks, MAX_DISKS);
            if (count <= 0) return failed("No disk was found.", 0);
            /* Start on one that can be used */
            at = 0;
            for (int i = count - 1; i >= 0; i--) {
                name_disk(g_names[i], &g_disks[i]);
                if (!install_refusal(&g_disks[i])) at = i;
            }
            where = P_DISK;
        } else if (where == P_DISK) {
            int d = choose_disk(count, at);
            if (d >= 0) at = d;
            where = d >= 0 ? P_SUMMARY : P_WELCOME;
        } else if (where == P_SUMMARY) {
            char copied[TEXT_MAX] = "Copied: NeolyxOS and its apps, ";
            add_number(copied, (plan->efi_bytes + plan->system_bytes) / 1000000 + 1);
            add(copied, " MB");
            const char *line[] = { g_names[at], "", "Erased: everything on this disk", copied,
                                   "Not copied: accounts, personal files, settings, installed apps" };
            where = page("Summary", "Ready to install", line, 5, "Enter: continue   Esc: back") ? P_CONFIRM : P_DISK;
        } else {
            if (confirmed(g_names[at])) break;
            where = P_SUMMARY;
        }
    }

    serial_puts("[INSTALL] STATE: Installing\n");
    shown_t shown = { g_names[at], 0, -1 };
    int erased = 0;
    const char *why = install_run(&g_disks[at], plan, show_progress, &shown, &erased);
    if (why) return failed(why, erased);

    static const char *const DONE[] = {
        "Every file on the new disk was checked.", "",
        "Remove the install disk before the computer starts again.",
        "Otherwise it may start from the install disk instead." };
    while (!page("Complete", "NeolyxOS is installed", DONE, 4, "Enter: restart")) { }
    return 0;
}

int installer_run_wizard(void) {
    if (bm_init(&g_ui, framebuffer, fb_width, fb_height, fb_pitch, 0, "") != 0) {
        serial_puts("[INSTALL] ERROR: this screen cannot show the installer\n");
        return -1;
    }
    install_plan_t plan;
    const char *why = install_plan_make(&plan);
    int rc = why ? failed(why, 0) : run(&plan);
    install_plan_free(&plan);
    return rc;
}
