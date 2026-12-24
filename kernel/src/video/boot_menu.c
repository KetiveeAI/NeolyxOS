/*
 * NeolyxOS Kernel - F2 boot menu: screen, keyboard and pointer
 *
 * See include/video/boot_menu.h. One row of large icons, a button under the
 * chosen one, Restart and Shut Down below; everything else is on the Options
 * page. Plain colours behind everything, so text and icons are blended
 * against a known colour and the slow framebuffer is only read for the few
 * pixels under the pointer.
 *
 * Artwork and letters come from tools/gen_boot_menu.py. Integer maths only.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "../../include/video/boot_menu.h"
#include "boot_menu_assets.h"

#define BG          0x000B0B12u         /* as the boot splash */
#define TILE_BG     0x00222230u         /* chosen */
#define HOVER_BG    0x00161620u         /* pointer on it */
#define CARD_BG     0x0015151Fu
#define ROW_BG      0x00262636u
#define LINE        0x003A3A50u
#define ACCENT      0x00E8700Fu         /* the desktop's */
#define ACCENT_HI   0x00F5842Au
#define TRACK       0x00404054u
#define WHITE       0x00FFFFFFu
#define TEXT        0x00D8D8E4u
#define DIM         0x009A9AAEu

#define MAX_DIM     16384
#define MIN_W       640
#define MIN_H       480

/* ============ Pixels ============ */

static uint32_t mix(uint32_t fg, uint32_t bg, uint32_t a) {
    uint32_t r = (((fg >> 16) & 0xFF) * a + ((bg >> 16) & 0xFF) * (255 - a) + 127) / 255;
    uint32_t g = (((fg >> 8) & 0xFF) * a + ((bg >> 8) & 0xFF) * (255 - a) + 127) / 255;
    uint32_t b = ((fg & 0xFF) * a + (bg & 0xFF) * (255 - a) + 127) / 255;
    return (r << 16) | (g << 8) | b;
}

static void put(bm_t *m, int32_t x, int32_t y, uint32_t c) {
    if (x >= 0 && y >= 0 && x < m->width && y < m->height) m->fb[(int64_t)y * m->stride + x] = c;
}

static void fill(bm_t *m, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t c) {
    for (int32_t j = 0; j < h; j++) for (int32_t i = 0; i < w; i++) put(m, x + i, y + j, c);
}

/* Part of a pixel, 0..16, inside a corner of radius @r; (i, j) counts from
 * the corner of the box. 4 x 4 samples, in eighths of a pixel. */
static uint32_t corner(int32_t i, int32_t j, int32_t r) {
    uint32_t n = 0;
    for (int32_t v = 1; v < 8; v += 2) for (int32_t u = 1; u < 8; u += 2) {
        int32_t dx = r * 8 - (i * 8 + u), dy = r * 8 - (j * 8 + v);
        if (dx <= 0 || dy <= 0 || dx * dx + dy * dy <= r * r * 64) n++;
    }
    return n;
}

/* Rounded box in one colour over another, with smooth corners */
static void box(bm_t *m, int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, uint32_t c, uint32_t bg) {
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (int32_t j = 0; j < h; j++) for (int32_t i = 0; i < w; i++) {
        int32_t ci = i < r ? i : w - 1 - i < r ? w - 1 - i : r;
        int32_t cj = j < r ? j : h - 1 - j < r ? h - 1 - j : r;
        uint32_t n = ci < r && cj < r ? corner(ci, cj, r) : 16;
        put(m, x + i, y + j, n == 16 ? c : mix(c, bg, n * 255 / 16));
    }
}

/* ============ Coverage pictures: letters and symbols ============ */

/*
 * One pixel of a coverage picture shown @num/2 times its size, @num 1, 2 or
 * 4: the average of four pixels, the pixel, or a smooth step between
 * neighbours.
 */
static uint32_t cover(const uint8_t *src, int32_t w, int32_t h, int32_t i, int32_t j, int num) {
    if (num == 2) return src[j * w + i];
    uint32_t sum = 0;
    if (num == 1) {
        for (int32_t v = 0; v < 2; v++) for (int32_t u = 0; u < 2; u++) {
            int32_t x = i * 2 + u, y = j * 2 + v;
            if (x < w && y < h) sum += src[y * w + x];
        }
        return sum / 4;
    }
    int32_t qx = i * 2 + 3, qy = j * 2 + 3;         /* quarters, plus one pixel */
    int32_t x0 = qx / 4 - 1, y0 = qy / 4 - 1;
    uint32_t fx = (uint32_t)qx % 4, fy = (uint32_t)qy % 4;
    for (int32_t v = 0; v < 2; v++) for (int32_t u = 0; u < 2; u++) {
        int32_t x = x0 + u, y = y0 + v;
        if (x < 0 || y < 0 || x >= w || y >= h) continue;
        sum += src[y * w + x] * (u ? fx : 4 - fx) * (v ? fy : 4 - fy);
    }
    return sum / 16;
}

static void mask(bm_t *m, int32_t x, int32_t y, const uint8_t *src, int32_t w, int32_t h, int num,
                 uint32_t c, uint32_t bg) {
    for (int32_t j = 0; j < h * num / 2; j++) for (int32_t i = 0; i < w * num / 2; i++) {
        uint32_t a = cover(src, w, h, i, j, num);
        if (a) put(m, x + i, y + j, mix(c, bg, a));
    }
}

/* Sizes: small letters are 15 px, large ones 30 px, twice that on 2x screens */
typedef struct { const bma_font_t *f; int num; } face_t;
static face_t face(const bm_t *m, int large) {
    face_t t = { large || m->scale == 2 ? &bma_font30 : &bma_font15, large && m->scale == 2 ? 4 : 2 };
    return t;
}

static const bma_glyph_t *glyph(const bma_font_t *f, char ch) {
    unsigned char c = (unsigned char)ch;
    if (c < BMA_FIRST || c > BMA_LAST) c = '?';
    return &f->glyphs[c - BMA_FIRST];
}

static int32_t text_width(const bm_t *m, const char *s, int large) {
    face_t t = face(m, large);
    int32_t w = 0;
    for (; *s; s++) w += glyph(t.f, *s)->adv64;
    return (w * t.num / 2 + 63) / 64;
}

static void text(bm_t *m, int32_t x, int32_t y, const char *s, int large, uint32_t c, uint32_t bg) {
    face_t t = face(m, large);
    int32_t pen = 0;
    for (; *s; s++) {
        const bma_glyph_t *g = glyph(t.f, *s);
        if (g->offset + (uint32_t)g->w * g->h <= t.f->size)
            mask(m, x + (pen * t.num / 2 + 32) / 64 + g->x * t.num / 2, y + g->y * t.num / 2,
                 t.f->data + g->offset, g->w, g->h, t.num, c, bg);
        pen += g->adv64;
    }
}

static void text_mid(bm_t *m, int32_t mid, int32_t y, const char *s, int large, uint32_t c, uint32_t bg) {
    text(m, mid - text_width(m, s, large) / 2, y, s, large, c, bg);
}

/* ============ Icons ============ */

static uint8_t g_opacity[BMA_ICON * BMA_ICON];

static void icon(bm_t *m, int32_t x, int32_t y, const bma_icon_t *p, uint32_t bg) {
    uint32_t n = 0;
    for (uint32_t k = 0; k + 1 < p->run_bytes; k += 2)
        for (uint32_t c = p->runs[k]; c && n < sizeof(g_opacity); c--) g_opacity[n++] = p->runs[k + 1];
    while (n < sizeof(g_opacity)) g_opacity[n++] = 0;

    int32_t side = BMA_ICON * m->scale;
    for (int32_t j = 0; j < side; j++) for (int32_t i = 0; i < side; i++) {
        if (m->scale == 1) {
            uint32_t at = (uint32_t)j * BMA_ICON + (uint32_t)i;
            if (g_opacity[at]) put(m, x + i, y + j, mix(p->palette[p->pixels[at]], bg, g_opacity[at]));
            continue;
        }
        /* Twice the size: a weighted mean of four neighbours */
        int32_t qx = i * 2 + 3, qy = j * 2 + 3;
        uint32_t a = 0, r = 0, g = 0, b = 0;
        for (int32_t v = 0; v < 2; v++) for (int32_t u = 0; u < 2; u++) {
            int32_t sx = qx / 4 - 1 + u, sy = qy / 4 - 1 + v;
            if (sx < 0 || sy < 0 || sx >= BMA_ICON || sy >= BMA_ICON) continue;
            uint32_t at = (uint32_t)sy * BMA_ICON + (uint32_t)sx, c = p->palette[p->pixels[at]];
            uint32_t w = g_opacity[at] * (uint32_t)(u ? qx % 4 : 4 - qx % 4) * (uint32_t)(v ? qy % 4 : 4 - qy % 4);
            a += w; r += ((c >> 16) & 0xFF) * w; g += ((c >> 8) & 0xFF) * w; b += (c & 0xFF) * w;
        }
        if (a >= 16) put(m, x + i, y + j, mix((r / a) << 16 | (g / a) << 8 | b / a, bg, a / 16));
    }
}

/* ============ Pointer ============ */

static void pointer_size(const bm_t *m, int32_t *w, int32_t *h, const uint8_t **src) {
    *w = m->scale == 2 ? BMA_POINTER2_W : BMA_POINTER1_W;
    *h = m->scale == 2 ? BMA_POINTER2_H : BMA_POINTER1_H;
    *src = m->scale == 2 ? bma_pointer2 : bma_pointer1;
}

/* The arrow's tip is one pixel (two on 2x) into its picture */
static void pointer_show(bm_t *m) {
    int32_t w, h;
    const uint8_t *src;
    if (!m->pointer || m->pointer_drawn) return;
    pointer_size(m, &w, &h, &src);
    for (int32_t j = 0; j < h; j++) for (int32_t i = 0; i < w; i++) {
        int32_t x = m->px - m->scale + i, y = m->py - m->scale + j;
        if (x < 0 || y < 0 || x >= m->width || y >= m->height) continue;
        uint32_t old = m->fb[(int64_t)y * m->stride + x] & 0xFFFFFFu;
        m->under[j * w + i] = old;
        uint32_t grey = src[(j * w + i) * 2], a = src[(j * w + i) * 2 + 1];
        if (a) put(m, x, y, mix(grey * 0x010101u, old, a));
    }
    m->pointer_drawn = 1;
}

static void pointer_hide(bm_t *m) {
    int32_t w, h;
    const uint8_t *src;
    if (!m->pointer_drawn) return;
    pointer_size(m, &w, &h, &src);
    for (int32_t j = 0; j < h; j++) for (int32_t i = 0; i < w; i++)
        put(m, m->px - m->scale + i, m->py - m->scale + j, m->under[j * w + i]);
    m->pointer_drawn = 0;
}

/* ============ Pages ============ */

#define PILL_W 104
#define PILL_H 34
#define ROUND  52

static bm_item_t *add(bm_t *m, bm_kind_t kind, bm_action_t action, const char *label,
                      int32_t x, int32_t y, int32_t w, int32_t h) {
    if (m->count >= BM_MAX_ITEMS) return 0;
    bm_item_t *t = &m->items[m->count++];
    t->kind = kind; t->action = action; t->label = label;
    t->x = x; t->y = y; t->w = w; t->h = h;
    return t;
}

static void layout(bm_t *m) {
    int32_t s = m->scale, mid = m->width / 2;
    m->count = 0;
    m->selected = 0;
    m->hover = -1;
    if (m->page == BM_PAGE_MAIN) {
        static const struct { bm_action_t a; const char *label; } T[] = {
            { BM_START, "NeolyxOS" }, { BM_RESCUE, "NeolyxOS Rescue" },
            { BM_BROWSER, "Zepra Browser" }, { BM_OPTIONS, "Options" } };
        int32_t w = 168 * s, gap = 24 * s;
        if (4 * w + 3 * gap > m->width - 16 * s) { gap = 4 * s; w = (m->width - 16 * s - 3 * gap) / 4; }
        int32_t x = mid - (4 * w + 3 * gap) / 2, y = m->height / 2 - 160 * s;
        if (y > m->height - 412 * s) y = m->height - 412 * s;   /* the hint stays clear of the buttons */
        for (int i = 0; i < 4; i++) add(m, BM_TILE, T[i].a, T[i].label, x + i * (w + gap), y, w, 192 * s);
        int32_t by = m->height - 116 * s;
        add(m, BM_ROUND, BM_RESTART, "Restart", mid - 110 * s, by, 100 * s, ROUND * s + 26 * s);
        add(m, BM_ROUND, BM_SHUT_DOWN, "Shut Down", mid + 10 * s, by, 100 * s, ROUND * s + 26 * s);
        return;
    }
    if (m->page == BM_PAGE_OPTIONS) {
        int32_t w = 520 * s, h = 50 * s, rows = 4 + !!(m->has & BM_HAS_INSTALL) + 2 * !!(m->has & BM_HAS_TOOLS);
        int32_t room = m->height - 206 * s;             /* between the title and Back */
        if (rows * h > room) h = room / rows;
        int32_t x = mid - w / 2, y = 96 * s + (room - rows * h) / 2;
        add(m, BM_ROW, BM_VERBOSE, "Show messages while starting", x, y, w, h); y += h;
        if (m->has & BM_HAS_INSTALL) { add(m, BM_ROW, BM_INSTALL, "Install NeolyxOS", x, y, w, h); y += h; }
        add(m, BM_ROW, BM_FIRMWARE, "Firmware settings", x, y, w, h); y += h;
        if (m->has & BM_HAS_TOOLS) {
            add(m, BM_ROW, BM_TERMINAL, "Terminal", x, y, w, h); y += h;
            add(m, BM_ROW, BM_DISK_TOOL, "Nucleus Disk", x, y, w, h); y += h;
        }
        add(m, BM_ROW, BM_HELP, "Help", x, y, w, h); y += h;
        add(m, BM_ROW, BM_ABOUT, "About NeolyxOS", x, y, w, h);
    }
    if (m->page == BM_PAGE_MESSAGE) return;
    int32_t y = m->height - 96 * s, w = PILL_W * s;
    if (m->page == BM_PAGE_FIRMWARE) {
        add(m, BM_PILL, BM_FIRMWARE, "Restart", mid + 8 * s, y, w, PILL_H * s);
        add(m, BM_PILL, BM_BACK, "Back", mid - 8 * s - w, y, w, PILL_H * s);
    } else {
        add(m, BM_PILL, BM_BACK, "Back", mid - w / 2, y, w, PILL_H * s);
    }
}

/* The button under the chosen icon */
static void tile_button(const bm_t *m, const bm_item_t *t, int32_t *x, int32_t *y) {
    *x = t->x + t->w / 2 - PILL_W * m->scale / 2;
    *y = t->y + t->h + 16 * m->scale;
}

static void pill(bm_t *m, int32_t x, int32_t y, const char *label, int chosen, int hover) {
    int32_t s = m->scale;
    uint32_t c = chosen ? (hover ? ACCENT_HI : ACCENT) : (hover ? LINE : ROW_BG);
    box(m, x, y, PILL_W * s, PILL_H * s, 17 * s, c, BG);
    text_mid(m, x + PILL_W * s / 2, y + 7 * s, label, 0, WHITE, c);
}

static const char *describe(bm_action_t a) {
    switch (a) {
        case BM_START:     return "Start this computer as usual";
        case BM_RESCUE:    return "Find help, read the start-up log, or start over";
        case BM_BROWSER:   return "Get help online, without signing in";
        case BM_OPTIONS:   return "Start-up messages, firmware settings, help";
        case BM_RESTART:   return "Restart this computer";
        case BM_SHUT_DOWN: return "Turn this computer off";
        default:           return "";
    }
}

static void draw_item(bm_t *m, int n) {
    if (n < 0 || n >= m->count) return;
    const bm_item_t *t = &m->items[n];
    int32_t s = m->scale, mid = t->x + t->w / 2;
    int chosen = n == m->selected, hover = n == m->hover;
    if (t->kind == BM_TILE) {
        uint32_t bg = chosen ? TILE_BG : hover ? HOVER_BG : BG;
        const bma_icon_t *p = t->action == BM_START ? &bma_neolyx : t->action == BM_RESCUE ? &bma_disk :
                              t->action == BM_BROWSER ? &bma_zepra : &bma_options;
        int32_t bx, by;
        box(m, t->x, t->y, t->w, t->h, 20 * s, bg, BG);
        icon(m, mid - BMA_ICON * s / 2, t->y + 16 * s, p, bg);
        text_mid(m, mid, t->y + 157 * s, t->label, 0, chosen ? WHITE : TEXT, bg);
        tile_button(m, t, &bx, &by);
        if (chosen) pill(m, bx, by, t->action == BM_OPTIONS ? "Open" : "Start", 1, hover);
        else fill(m, bx, by, PILL_W * s, PILL_H * s, BG);
    } else if (t->kind == BM_ROUND) {
        uint32_t c = chosen ? ACCENT : hover ? LINE : ROW_BG;
        fill(m, t->x, t->y, t->w, t->h, BG);
        box(m, mid - ROUND * s / 2, t->y, ROUND * s, ROUND * s, ROUND * s / 2, c, BG);
        mask(m, mid - BMA_SYMBOL * s / 2, t->y + (ROUND - BMA_SYMBOL) * s / 2,
             t->action == BM_RESTART ? bma_restart : bma_power, BMA_SYMBOL, BMA_SYMBOL, 2 * s, WHITE, c);
        text_mid(m, mid, t->y + (ROUND + 7) * s, t->label, 0, chosen ? WHITE : DIM, BG);
    } else if (t->kind == BM_ROW) {
        uint32_t bg = chosen ? ROW_BG : hover ? 0x001D1D2Au : CARD_BG;
        box(m, t->x + 4 * s, t->y + 3 * s, t->w - 8 * s, t->h - 6 * s, 10 * s, bg, CARD_BG);
        text(m, t->x + 22 * s, t->y + t->h / 2 - 9 * s, t->label, 0, chosen ? WHITE : TEXT, bg);
        if (t->action == BM_VERBOSE) {
            int32_t x = t->x + t->w - 64 * s, y = t->y + t->h / 2 - 12 * s;
            uint32_t c = m->verbose ? ACCENT : TRACK;
            box(m, x, y, 42 * s, 24 * s, 12 * s, c, bg);
            box(m, x + (m->verbose ? 21 : 3) * s, y + 3 * s, 18 * s, 18 * s, 9 * s, WHITE, c);
        } else {
            text(m, t->x + t->w - 34 * s, t->y + t->h / 2 - 9 * s, ">", 0, DIM, bg);
        }
    } else {
        pill(m, t->x, t->y, t->label, chosen, hover);
    }
}

/* The line that says what the chosen item does (main page) */
static void draw_hint(bm_t *m) {
    if (m->page != BM_PAGE_MAIN || m->count <= m->selected) return;
    int32_t s = m->scale, y = m->items[0].y + m->items[0].h + 74 * s;
    fill(m, 0, y, m->width, 26 * s, BG);
    text_mid(m, m->width / 2, y, describe(m->items[m->selected].action), 0, DIM, BG);
}

static void lines(bm_t *m, int32_t y, const char *const *l, int n) {
    for (int i = 0; i < n; i++) text_mid(m, m->width / 2, y + i * 28 * m->scale, l[i], 0, TEXT, BG);
}

void bm_show(bm_t *m, bm_page_t page) {
    if (!m || !m->fb) return;
    int32_t s = m->scale, mid = m->width / 2, h = m->height;
    m->pointer_drawn = 0;                   /* everything is drawn anew */
    int back = page == BM_PAGE_OPTIONS && m->page != BM_PAGE_MAIN;
    if (m->page == BM_PAGE_OPTIONS) m->option = m->selected;
    m->page = page;
    layout(m);
    if (back && m->option < m->count) m->selected = m->option;
    fill(m, 0, 0, m->width, h, BG);
    if (page == BM_PAGE_OPTIONS && m->count > 1) {
        const bm_item_t *a = &m->items[0], *z = &m->items[m->count - 2];
        text_mid(m, mid, a->y - 74 * s, "Options", 1, WHITE, BG);
        box(m, a->x, a->y - 5 * s, a->w, z->y + z->h - a->y + 10 * s, 14 * s, CARD_BG, BG);
    } else if (page == BM_PAGE_HELP) {
        static const char *const HELP[] = {
            "Arrow keys choose, Enter starts, Esc goes back. The mouse works too.", "",
            "NeolyxOS doesn't start? Open NeolyxOS Rescue and read the start-up log,",
            "or look for help online with Zepra Browser.", "",
            "Forgot the password? Erase and Start Over in NeolyxOS Rescue deletes",
            "everything on this computer and sets it up again." };
        text_mid(m, mid, h / 2 - 170 * s, "Help", 1, WHITE, BG);
        lines(m, h / 2 - 100 * s, HELP, 7);
    } else if (page == BM_PAGE_ABOUT) {
        icon(m, mid - BMA_ICON * s / 2, h / 2 - 160 * s, &bma_neolyx, BG);
        text_mid(m, mid, h / 2 - 10 * s, "NeolyxOS", 1, WHITE, BG);
        text_mid(m, mid, h / 2 + 40 * s, m->version, 0, TEXT, BG);
        text_mid(m, mid, h / 2 + 68 * s, "Copyright (c) 2025-2026 KetiveeAI", 0, DIM, BG);
    } else if (page == BM_PAGE_FIRMWARE) {
        static const char *const FW[] = {
            "These are the settings of the computer itself, not of NeolyxOS.",
            "Restart, then press the key your computer shows at once:",
            "usually Del, F2, F10, F12 or Esc." };
        text_mid(m, mid, h / 2 - 110 * s, "Firmware settings", 1, WHITE, BG);
        lines(m, h / 2 - 40 * s, FW, 3);
    } else if (page == BM_PAGE_MESSAGE) {
        if (m->message[0]) text_mid(m, mid, h / 2 - 50 * s, m->message[0], 1, WHITE, BG);
        if (m->message[1]) text_mid(m, mid, h / 2 + 10 * s, m->message[1], 0, DIM, BG);
        return;                             /* nothing to point at */
    }
    for (int i = 0; i < m->count; i++) draw_item(m, i);
    draw_hint(m);
    pointer_show(m);
}

void bm_message(bm_t *m, const char *title, const char *line) {
    if (!m) return;
    m->message[0] = title;
    m->message[1] = line;
    bm_show(m, BM_PAGE_MESSAGE);
}

void bm_sheet(bm_t *m, const bm_sheet_t *p) {
    if (!m || !m->fb || !p) return;
    int32_t s = m->scale, mid = m->width / 2, step = 28 * s;
    int n = p->lines < 0 ? 0 : p->lines > BM_SHEET_LINES ? BM_SHEET_LINES : p->lines;
    int32_t y = m->height / 2 - n * step / 2 + 10 * s, bar = m->width / 2;
    m->pointer_drawn = 0;
    fill(m, 0, 0, m->width, m->height, BG);
    if (p->title) text_mid(m, mid, y - 74 * s, p->title, 1, WHITE, BG);
    for (int i = 0; i < n; i++, y += step) {
        if (!p->line[i]) continue;
        if (i == p->chosen) {
            int32_t w = text_width(m, p->line[i], 0) + 32 * s;
            box(m, mid - w / 2, y - 5 * s, w, step, 8 * s, ACCENT, BG);
        }
        text_mid(m, mid, y, p->line[i], 0, i == p->chosen ? WHITE : TEXT, i == p->chosen ? ACCENT : BG);
    }
    if (p->percent >= 0) {
        int32_t done = bar * (p->percent > 100 ? 100 : p->percent) / 100;
        fill(m, mid - bar / 2, y + 14 * s, bar, 6 * s, TRACK);
        fill(m, mid - bar / 2, y + 14 * s, done, 6 * s, ACCENT);
    }
    if (p->hint) text_mid(m, mid, m->height - 60 * s, p->hint, 0, DIM, BG);
}

int bm_init(bm_t *m, volatile uint32_t *fb, uint32_t width, uint32_t height, uint32_t pitch,
            uint32_t has, const char *version) {
    if (!m) return -1;
    *m = (bm_t){ 0 };
    if (!fb || width < MIN_W || height < MIN_H || width > MAX_DIM || height > MAX_DIM ||
        (pitch & 3) || pitch / 4 < width || pitch / 4 > 0x7FFFFFFFu / 4) return -1;
    m->fb = fb;
    m->width = (int32_t)width;
    m->height = (int32_t)height;
    m->stride = (int32_t)(pitch / 4);
    m->scale = height >= 1440 && width >= 2400 ? 2 : 1;     /* as the splash */
    m->has = has;
    m->version = version ? version : "";
    m->px = m->width / 2;
    m->py = m->height * 3 / 4;                              /* on nothing */
    m->hover = -1;
    return 0;
}

/* ============ Input ============ */

static void choose(bm_t *m, int n) {
    int old = m->selected;
    if (n < 0 || n >= m->count || n == old) return;
    m->selected = n;
    draw_item(m, old);
    draw_item(m, n);
    draw_hint(m);
}

static bm_action_t activate(bm_t *m) {
    if (m->selected >= m->count) return BM_NONE;
    bm_action_t a = m->items[m->selected].action;
    switch (a) {
        case BM_OPTIONS: bm_show(m, BM_PAGE_OPTIONS); return a;
        case BM_HELP:    bm_show(m, BM_PAGE_HELP);    return a;
        case BM_ABOUT:   bm_show(m, BM_PAGE_ABOUT);   return a;
        case BM_BACK:    bm_show(m, m->page == BM_PAGE_OPTIONS ? BM_PAGE_MAIN : BM_PAGE_OPTIONS); return a;
        case BM_VERBOSE: m->verbose = !m->verbose; draw_item(m, m->selected); return a;
        case BM_FIRMWARE:                       /* says first what it will do */
            if (m->page == BM_PAGE_FIRMWARE) return a;
            bm_show(m, BM_PAGE_FIRMWARE);
            return BM_NONE;
        default: return a;
    }
}

bm_action_t bm_key(bm_t *m, uint8_t scancode) {
    if (!m || !m->fb || (scancode & 0x80) || m->page == BM_PAGE_MESSAGE) return BM_NONE;
    int n = m->selected, step = 0;
    bm_action_t done = BM_NONE;
    pointer_hide(m);
    switch (scancode) {
        case 0x4B: step = -1; break;                                        /* left */
        case 0x4D: step = 1; break;                                         /* right */
        case 0x48: step = m->page == BM_PAGE_MAIN ? (n >= 4 ? -n : 0) : -1; break;      /* up */
        case 0x50: step = m->page == BM_PAGE_MAIN ? (n < 4 ? 4 - n : 0) : 1; break;     /* down */
        case 0x0F: step = n + 1 < m->count ? 1 : -n; break;                 /* Tab: round and round */
        case 0x1C: case 0x39: done = activate(m); break;                    /* Enter, space */
        case 0x01:                                                          /* Esc */
            if (m->page != BM_PAGE_MAIN) {
                bm_show(m, m->page == BM_PAGE_OPTIONS ? BM_PAGE_MAIN : BM_PAGE_OPTIONS);
                done = BM_BACK;
            }
            break;
        default: break;
    }
    if (step) choose(m, n + step);
    pointer_show(m);
    return done;
}

static int inside(int32_t px, int32_t py, int32_t x, int32_t y, int32_t w, int32_t h) {
    return px >= x && py >= y && px < x + w && py < y + h;
}

/* Item under the pointer, -1 for none. *button: on the chosen icon's button. */
static int under(const bm_t *m, int *button) {
    *button = 0;
    for (int i = 0; i < m->count; i++) {
        const bm_item_t *t = &m->items[i];
        if (inside(m->px, m->py, t->x, t->y, t->w, t->h)) return i;
        if (t->kind == BM_TILE && i == m->selected) {
            int32_t x, y;
            tile_button(m, t, &x, &y);
            if (inside(m->px, m->py, x, y, PILL_W * m->scale, PILL_H * m->scale)) { *button = 1; return i; }
        }
    }
    return -1;
}

/*
 * The first click on an icon chooses it and shows its button; a click on the
 * button, or a second one on the icon, starts it. Rows and buttons work at
 * once.
 */
bm_action_t bm_mouse(bm_t *m, int32_t dx, int32_t dy, uint8_t buttons) {
    if (!m || !m->fb || !m->pointer || m->page == BM_PAGE_MESSAGE) return BM_NONE;
    if (dx < -MAX_DIM || dx > MAX_DIM || dy < -MAX_DIM || dy > MAX_DIM) dx = dy = 0;
    bm_action_t done = BM_NONE;
    int button, press = (buttons & 1) && !(m->buttons & 1);
    m->buttons = buttons;
    pointer_hide(m);
    m->px += dx * m->scale;
    m->py += dy * m->scale;
    if (m->px < 0) m->px = 0;
    if (m->py < 0) m->py = 0;
    if (m->px >= m->width) m->px = m->width - 1;
    if (m->py >= m->height) m->py = m->height - 1;

    int at = under(m, &button);
    if (at != m->hover) {
        int old = m->hover;
        m->hover = at;
        draw_item(m, old);
        draw_item(m, at);
    }
    if (press && at >= 0) {
        int again = at == m->selected;
        choose(m, at);
        if (again || button || m->items[at].kind != BM_TILE) done = activate(m);
    }
    pointer_show(m);
    return done;
}

const char *bm_action_name(bm_action_t a) {
    switch (a) {
        case BM_START:     return "NeolyxOS";
        case BM_RESCUE:    return "NeolyxOS Rescue";
        case BM_BROWSER:   return "Zepra Browser";
        case BM_RESTART:   return "Restart";
        case BM_SHUT_DOWN: return "Shut Down";
        case BM_FIRMWARE:  return "Firmware settings";
        case BM_INSTALL:   return "Install NeolyxOS";
        case BM_TERMINAL:  return "Terminal";
        case BM_DISK_TOOL: return "Nucleus Disk";
        case BM_OPTIONS:   return "Options";
        case BM_HELP:      return "Help";
        case BM_ABOUT:     return "About";
        case BM_VERBOSE:   return "Show messages while starting";
        case BM_BACK:      return "Back";
        default:           return "";
    }
}
