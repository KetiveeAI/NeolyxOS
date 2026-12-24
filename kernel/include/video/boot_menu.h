/*
 * NeolyxOS Kernel - F2 boot menu: screen, keyboard and pointer
 *
 * What the menu shows and how it reacts, without hardware access: the caller
 * (boot_firmware.c) hands over key and mouse data and does what it is told.
 * It runs before there is a userspace, which is why it is in the kernel;
 * everything it can start lives outside. tests/host/boot_menu_test.c runs it
 * on a drawing surface in memory.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYXOS_BOOT_MENU_H
#define NEOLYXOS_BOOT_MENU_H

#include <stdint.h>

/* What a key or click asks the caller to do */
typedef enum {
    BM_NONE = 0,
    BM_START,           /* NeolyxOS */
    BM_RESCUE,
    BM_BROWSER,         /* Rescue with Zepra */
    BM_RESTART,
    BM_SHUT_DOWN,
    BM_FIRMWARE,        /* restart, to open the computer's own settings */
    BM_INSTALL,
    BM_TERMINAL,        /* developer builds only */
    BM_DISK_TOOL,       /* developer builds only */
    /* Handled inside */
    BM_OPTIONS, BM_HELP, BM_ABOUT, BM_VERBOSE, BM_BACK
} bm_action_t;

typedef enum { BM_PAGE_MAIN, BM_PAGE_OPTIONS, BM_PAGE_HELP, BM_PAGE_ABOUT, BM_PAGE_FIRMWARE, BM_PAGE_MESSAGE } bm_page_t;

/* Entries only some builds have */
#define BM_HAS_INSTALL  0x1u
#define BM_HAS_TOOLS    0x2u

#define BM_MAX_ITEMS    10
#define BM_POINTER_MAX  (36 * 52)       /* pointer pixels on a 2x screen */

typedef enum { BM_TILE, BM_ROUND, BM_ROW, BM_PILL } bm_kind_t;
typedef struct {
    int32_t x, y, w, h;
    bm_kind_t kind;
    bm_action_t action;
    const char *label;
} bm_item_t;

typedef struct {
    volatile uint32_t *fb;
    int32_t width, height, stride;      /* stride in pixels */
    int32_t scale;                      /* 1, or 2 on large screens */
    uint32_t has;                       /* BM_HAS_* */
    const char *version;
    bm_page_t page;
    bm_item_t items[BM_MAX_ITEMS];
    int count;
    int selected, hover;                /* hover: -1 = pointer on nothing */
    int option;                         /* chosen on the Options page when it was left */
    int verbose;                        /* show the start-up messages */
    const char *message[2];
    int32_t px, py;                     /* pointer tip */
    int pointer;                        /* 1 = there is a mouse */
    int pointer_drawn;
    uint8_t buttons;
    uint32_t under[BM_POINTER_MAX];     /* what the pointer covers */
} bm_t;

/* 0, or -1 when the framebuffer cannot be used */
int bm_init(bm_t *m, volatile uint32_t *fb, uint32_t width, uint32_t height, uint32_t pitch,
            uint32_t has, const char *version);

/* Clear the screen and draw a page. bm_message: @title and one line. */
void bm_show(bm_t *m, bm_page_t page);
void bm_message(bm_t *m, const char *title, const char *line);

/* A plain page of centred lines in the menu's look, for the installer */
#define BM_SHEET_LINES 12
typedef struct {
    const char *title;
    const char *line[BM_SHEET_LINES];
    int lines;
    int chosen;                 /* line shown as chosen, or -1 */
    int percent;                /* 0 to 100 shows a bar below the lines, or -1 */
    const char *hint;           /* bottom line, or NULL */
} bm_sheet_t;
void bm_sheet(bm_t *m, const bm_sheet_t *sheet);

/* A key press (scan code set 1), a mouse movement in counts (down is
 * positive) with its button bits. Both draw what changed. */
bm_action_t bm_key(bm_t *m, uint8_t scancode);
bm_action_t bm_mouse(bm_t *m, int32_t dx, int32_t dy, uint8_t buttons);

/* Text for the log: "Rescue", "Options", ... */
const char *bm_action_name(bm_action_t a);

#endif /* NEOLYXOS_BOOT_MENU_H */
