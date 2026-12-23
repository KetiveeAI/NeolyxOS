/*
 * NeolyxOS Store - its window
 *
 *   rail   All Apps, the categories, Updates, and at the bottom the date of
 *          the list and Check for Updates
 *   page   a search field and the apps, or one app
 *   strip  the result of the last thing the user did
 *
 * No ratings, download counts, advertising or recommendations
 * (docs/desktop/proposals/store-client.md, section 9). Everything shown
 * comes from the signed catalogue and is drawn as plain text. What a button
 * does is decided in store_model.c.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "store_view.h"
#include "app_view.h"
#include "nxframe.h"
#include "nxglass.h"
#include "nxicons.h"
#include "nxsyscall.h"
#include "nxui.h"

#define RAIL_W     196.0f
#define TOP_H      56.0f
#define BANNER_H   58.0f
#define ROW_H      68.0f
#define PAD        24.0f
#define BTN_W      96.0f
#define ICON_SLOTS 12

enum { HIT_NONE = 0, HIT_ALL, HIT_CATEGORY, HIT_UPDATES, HIT_CHECK, HIT_SEARCH, HIT_ROW, HIT_ROW_BUTTON, HIT_BACK, HIT_BUTTON };

typedef struct { uint32_t version, off; int used; uint32_t age; nxc_surface_t s; } icon_slot_t;

static struct {
    store_model_t *m;
    uint32_t win_id;
    int frames, was_focused;
    char page[NXMANIFEST_BUNDLE_ID_MAX];    /* the app shown alone, "" = the list */
    float list_scroll, page_scroll, max_scroll;
    int selected;
    int search_focus, ctrl;
    int32_t mx, my;
    int pressed, pressed_i;                 /* what the button went down on */
    uint32_t age;
    icon_slot_t icons[ICON_SLOTS];
} g;
static uint32_t g_pixels[ICON_SLOTS][STORE_ICON_DIM * STORE_ICON_DIM];

static int same_text(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

/* ============ Layout ============ */

typedef struct { nxc_rect_t all, rail, main, search, banner, body, strip, check; } layout_t;

static layout_t layout(const desktop_window_t *win) {
    char t[STORE_TEXT_MAX], s[STORE_TEXT_MAX];
    layout_t l;
    l.all = nxc_rect((float)win->x, (float)(win->y + APP_VIEW_TITLE_H), (float)win->width, (float)win->height);
    l.rail = nxc_rect(l.all.x, l.all.y, RAIL_W, l.all.h);
    float x = l.all.x + RAIL_W, w = l.all.w - RAIL_W, y = l.all.y + TOP_H;
    float strip = g.m->note_kind == STORE_NOTE_NONE ? 0.0f : NXFRAME_STRIP_H;
    float banner = store_banner(g.m, t, s) == STORE_NOTE_NONE ? 0.0f : BANNER_H;
    if (w < 0.0f) w = 0.0f;
    l.main = nxc_rect(x, l.all.y, w, l.all.h);
    float sw = w * 0.45f > 260.0f ? 260.0f : w * 0.45f;
    l.search = nxc_rect(x + w - PAD - sw, l.all.y + 13.0f, sw, NXGLASS_FIELD_H);
    l.banner = nxc_rect(x + PAD, y, w - 2 * PAD, banner);
    y += banner;
    float h = l.all.y + l.all.h - strip - y;
    l.body = nxc_rect(x, y, w, h > 0.0f ? h : 0.0f);
    l.strip = nxc_rect(x, l.all.y + l.all.h - strip, w, strip);
    l.check = nxc_rect(l.rail.x + 14.0f, l.rail.y + l.rail.h - 42.0f, RAIL_W - 28.0f, NXGLASS_BUTTON_H);
    return l;
}

static nxc_rect_t rail_row(const layout_t *l, int i) {        /* All, categories, then Updates below a gap */
    float y = l->rail.y + 8.0f + NXFRAME_RAIL_GROUP_H + (float)i * NXFRAME_RAIL_ROW_H;
    if (i > g.m->category_count) y += NXFRAME_RAIL_GROUP_H;
    return nxc_rect(l->rail.x, y, l->rail.w, NXFRAME_RAIL_ROW_H);
}
static nxc_rect_t list_row(const layout_t *l, int i) {
    return nxc_rect(l->body.x, l->body.y + (float)i * ROW_H - g.list_scroll, l->body.w, ROW_H);
}
static nxc_rect_t row_button(nxc_rect_t r) { return nxc_rect(r.x + r.w - PAD - BTN_W, r.y + 20.0f, BTN_W, NXGLASS_BUTTON_H); }
static nxc_rect_t back_rect(const layout_t *l) { return nxc_rect(l->main.x + PAD - 8.0f, l->all.y + 14.0f, 92.0f, NXGLASS_BUTTON_H); }
static nxc_rect_t page_button(const layout_t *l) {
    return nxc_rect(l->body.x + PAD + 116.0f, l->body.y + 72.0f - g.page_scroll, 170.0f, NXGLASS_BUTTON_H);
}

static int hit(const layout_t *l, int32_t x, int32_t y, int *i) {
    store_row_t r;
    *i = 0;
    if (nxglass_hit(l->rail, x, y)) {
        if (nxglass_hit(l->check, x, y)) return HIT_CHECK;
        if ((float)y >= l->check.y - 30.0f) return HIT_NONE;
        for (int k = 0; k <= g.m->category_count + 1; k++) {
            if (!nxglass_hit(rail_row(l, k), x, y)) continue;
            *i = k - 1;
            return k == 0 ? HIT_ALL : k <= g.m->category_count ? HIT_CATEGORY : HIT_UPDATES;
        }
        return HIT_NONE;
    }
    if (nxglass_hit(l->search, x, y)) return HIT_SEARCH;
    if (g.page[0]) {
        if (nxglass_hit(back_rect(l), x, y)) return HIT_BACK;
        if (nxglass_hit(l->body, x, y) && nxglass_hit(page_button(l), x, y)) return HIT_BUTTON;
        return HIT_NONE;
    }
    if (!nxglass_hit(l->body, x, y)) return HIT_NONE;
    *i = (int)(((float)y - l->body.y + g.list_scroll) / ROW_H);
    if (store_row(g.m, *i, &r) != 0) return HIT_NONE;
    return nxglass_hit(row_button(list_row(l, *i)), x, y) ? HIT_ROW_BUTTON : HIT_ROW;
}

/* ============ Doing ============ */

static void show_page(const char *id) {
    int n = 0;
    while (id[n] && n < (int)sizeof(g.page) - 1) { g.page[n] = id[n]; n++; }
    g.page[n] = '\0';
    g.page_scroll = 0.0f;
}

static void show_list(const char *category, int updates) {
    g.page[0] = '\0';
    g.list_scroll = 0.0f;
    g.selected = -1;
    store_set_category(g.m, category, updates);
}

static void act(const store_row_t *r) {
    switch (r->action) {
    case STORE_ACT_INSTALL:
    case STORE_ACT_UPDATE:
        (void)store_get(g.m, r->app.bundle_id);
        break;
    case STORE_ACT_BUSY:
        store_cancel(g.m);
        break;
    default:
        break;
    }
}

/* A button that does something now */
static int usable(const store_row_t *r) {
    if (r->action == STORE_ACT_INSTALL || r->action == STORE_ACT_UPDATE) return g.m->step == STORE_IDLE;
    return r->action == STORE_ACT_BUSY && g.m->step == STORE_GET_PACKAGE;
}

static void do_hit(int what, int i) {
    store_row_t r;
    switch (what) {
    case HIT_ALL:      show_list(0, 0); break;
    case HIT_CATEGORY: if (i >= 0 && i < g.m->category_count) show_list(g.m->categories[i], 0); break;
    case HIT_UPDATES:  show_list(0, 1); break;
    case HIT_CHECK:    (void)store_check(g.m); break;
    case HIT_SEARCH:   g.search_focus = 1; break;
    case HIT_BACK:     g.page[0] = '\0'; break;
    case HIT_ROW:
        if (store_row(g.m, i, &r) == 0) { g.selected = i; show_page(r.app.bundle_id); }
        break;
    case HIT_ROW_BUTTON:
        if (store_row(g.m, i, &r) == 0 && usable(&r)) act(&r);
        break;
    case HIT_BUTTON:
        if (store_find(g.m, g.page, &r) == 0 && usable(&r)) act(&r);
        break;
    default:
        break;
    }
}

/* ============ Drawing ============ */

static void draw_icon(nxc_canvas_t *c, const store_row_t *r, float x, float y, float size) {
    uint32_t bytes = 0;
    const uint8_t *file = store_icon(g.m, &r->app, &bytes);
    icon_slot_t *s = 0, *old = &g.icons[0];
    for (int i = 0; file && i < ICON_SLOTS; i++) {
        icon_slot_t *k = &g.icons[i];
        if (k->used && k->version == g.m->icons_version && k->off == r->app.icon_off) { s = k; break; }
        if (!k->used || k->age < old->age) old = k;
    }
    if (file && !s) {
        uint32_t *px = g_pixels[old - g.icons];
        old->used = 0;
        old->age = 0;
        if (store_icon_pixels(file, bytes, px) == 0 &&
            nxc_surface_wrap(&old->s, px, STORE_ICON_DIM, STORE_ICON_DIM, STORE_ICON_DIM, 0) == NXC_OK) {
            old->used = 1;
            old->version = g.m->icons_version;
            old->off = r->app.icon_off;
            s = old;
        }
    }
    if (!s) {                              /* never a system app's icon chosen by name */
        (void)nxapp_icon_draw(c, NXAPP_GENERIC, x, y, size, 255);
        return;
    }
    s->age = ++g.age;
    (void)nxc_draw_surface(c, &s->s, (nxc_irect_t){ 0, 0, STORE_ICON_DIM, STORE_ICON_DIM }, nxc_rect(x, y, size, size), 255, NXC_FILTER_SMOOTH);
}

static const char *label_of(const store_row_t *r) {
    switch (r->action) {
    case STORE_ACT_INSTALL:  return "Install";
    case STORE_ACT_UPDATE:   return "Update";
    case STORE_ACT_INSTALLED:     return "Installed";
    case STORE_ACT_BUSY:     return g.m->step == STORE_GET_PACKAGE ? "Cancel" : "Checking";
    case STORE_ACT_NEEDS_OS: return "Not yet";
    default:                 return "Install";
    }
}

static void draw_button(nxc_canvas_t *c, nxc_rect_t b, const store_row_t *r, int what, int hovered) {
    uint32_t st = usable(r) ? 0 : NXGLASS_DISABLED;
    int primary = r->action == STORE_ACT_INSTALL || r->action == STORE_ACT_UPDATE;
    if (!st && hovered) st = NXGLASS_HOVER | (g.pressed == what ? NXGLASS_PRESSED : 0);
    (void)nxglass_button(c, b, label_of(r), primary ? NXGLASS_BUTTON_PRIMARY : NXGLASS_BUTTON_DEFAULT, st);
}

/* What the download does, in a few words; 0..1, or below 0 when not known */
static float progress(char *text, int cap) {
    const fetch_client_t *f = &g.m->fetch;
    char a[24], b[24];
    int n = 0;
    const char *parts[4] = { "Starting", "", "", "" };
    if (g.m->step == STORE_GIVE_PACKAGE) parts[0] = "Asking NeolyxOS to install it";
    else if (f->state == FETCH_RETRYING) parts[0] = "Connection lost. Trying again in a moment";
    else if (f->total) {
        store_size(f->done, a, sizeof(a));
        store_size(f->total, b, sizeof(b));
        parts[0] = a; parts[1] = " of "; parts[2] = b;
    }
    for (int k = 0; k < 4; k++) for (const char *p = parts[k]; *p && n < cap - 1; p++) text[n++] = *p;
    text[n] = '\0';
    return f->total && g.m->step == STORE_GET_PACKAGE ? (float)f->done / (float)f->total : -1.0f;
}

static void draw_rail(nxc_canvas_t *c, const layout_t *l, int hot, int hot_i) {
    const nxui_theme_t *t = nxui_theme();
    store_model_t *m = g.m;
    char n[12] = "";
    (void)nxframe_rail(c, l->rail);
    (void)nxframe_rail_group(c, l->rail.x + NXFRAME_RAIL_PAD, l->rail.y + 8.0f, l->rail.w, "Browse");
    int all = !m->updates_only && !m->category[0];
    for (int i = 0; i <= m->category_count + 1; i++) {
        nxc_rect_t r = rail_row(l, i);
        int updates = i == m->category_count + 1;
        const char *label = i == 0 ? "All Apps" : updates ? "Updates" : m->categories[i - 1];
        int on = i == 0 ? all : updates ? m->updates_only : !m->updates_only && same_text(label, m->category);
        int over = i == 0 ? hot == HIT_ALL : updates ? hot == HIT_UPDATES : (hot == HIT_CATEGORY && hot_i == i - 1);
        if (r.y + r.h > l->check.y - 30.0f) break;
        if (updates) {
            (void)nxframe_rail_group(c, l->rail.x + NXFRAME_RAIL_PAD, r.y - NXFRAME_RAIL_GROUP_H, l->rail.w, "This Computer");
            int v = m->updates > 999 ? 999 : m->updates, k = 0;
            if (v >= 100) n[k++] = (char)('0' + v / 100);
            if (v >= 10) n[k++] = (char)('0' + v / 10 % 10);
            if (v) n[k++] = (char)('0' + v % 10);
            n[k] = '\0';
        }
        (void)nxframe_rail_item(c, r, i == 0 ? NXSYM_GRID : updates ? NXSYM_CHEVRON_UP : -1, label, updates && n[0] ? n : 0,
                                (on ? NXFRAME_SELECTED : 0) | (over ? NXFRAME_HOVER : 0));
    }
    char line[48] = "No list yet";
    if (m->lists.catalogue_file) {
        const char *p = "List of ";
        int k = 0;
        for (; p[k]; k++) line[k] = p[k];
        store_date(m->lists.catalogue.issued, line + k, (int)sizeof(line) - k);
    }
    (void)nxui_text(c, NXUI_TEXT_CAPTION, l->check.x + 2.0f, l->check.y - 10.0f, line, t->text_secondary, 0);
    int busy = m->step != STORE_IDLE || m->status == NXSTORE_NOT_SET_UP;
    (void)nxglass_button(c, l->check, store_checking(m) ? "Checking..." : "Check for Updates", NXGLASS_BUTTON_DEFAULT,
                         busy ? NXGLASS_DISABLED : hot == HIT_CHECK ? NXGLASS_HOVER : 0);
}

static void draw_banner(nxc_canvas_t *c, const layout_t *l) {
    const nxui_theme_t *t = nxui_theme();
    char title[STORE_TEXT_MAX], text[STORE_TEXT_MAX];
    store_note_t k = store_banner(g.m, title, text);
    if (k == STORE_NOTE_NONE) return;
    nxc_rect_t r = nxc_rect(l->banner.x, l->banner.y, l->banner.w, BANNER_H - 8.0f);
    (void)nxframe_panel(c, r);
    (void)nxsym_draw(c, k == STORE_NOTE_WARNING ? NXSYM_WARNING : NXSYM_INFO, r.x + 24.0f, r.y + 25.0f, 20.0f,
                     k == STORE_NOTE_WARNING ? t->warning : t->text_secondary, 1.0f);
    (void)nxui_text(c, NXUI_TEXT_BODY_SEMIBOLD, r.x + 46.0f, r.y + 20.0f, title, t->text_primary, 0);
    nxc_text_opts_t o = { 0 };
    o.max_width = r.w - 60.0f;
    (void)nxui_text(c, NXUI_TEXT_FOOTNOTE, r.x + 46.0f, r.y + 38.0f, text, t->text_secondary, &o);
}

static void draw_list(nxc_canvas_t *c, const layout_t *l, int hot, int hot_i) {
    const nxui_theme_t *t = nxui_theme();
    int n = g.m->shown_count, first = (int)(g.list_scroll / ROW_H);
    if (n == 0) {
        const char *say = g.m->search[0] ? "No app matches your search."
                        : g.m->updates_only ? "Your apps are up to date."
                        : store_checking(g.m) ? "Getting the list of apps..." : "No apps to show.";
        (void)nxui_text_in_rect(c, NXUI_TEXT_CALLOUT, nxc_rect(l->body.x, l->body.y + 40.0f, l->body.w, 40.0f), say, t->text_secondary, NXC_ALIGN_CENTER);
        return;
    }
    for (int i = first < 0 ? 0 : first; i < n; i++) {
        nxc_rect_t r = list_row(l, i), b = row_button(r);
        store_row_t a;
        if (r.y > l->body.y + l->body.h) break;
        if (store_row(g.m, i, &a) != 0) continue;
        if (i == g.selected) (void)nxframe_selection(c, r);
        else if (hot == HIT_ROW && hot_i == i) (void)nxframe_row_wash(c, r, NXFRAME_HOVER);
        draw_icon(c, &a, r.x + PAD, r.y + 11.0f, 46.0f);
        nxc_text_opts_t o = { 0 };
        float x = r.x + PAD + 62.0f;
        o.max_width = b.x - x - 16.0f;
        if (o.max_width > 20.0f) {
            (void)nxui_text(c, NXUI_TEXT_TITLE3, x, r.y + 24.0f, a.app.name, t->text_primary, &o);
            (void)nxui_text(c, NXUI_TEXT_BODY, x, r.y + 41.0f, a.app.summary, t->text_secondary, &o);
            if (a.action == STORE_ACT_BUSY) {
                char s[64];
                float p = progress(s, sizeof(s));
                (void)nxglass_progress(c, nxc_rect(x, r.y + 53.0f, o.max_width > 260.0f ? 260.0f : o.max_width, 4.0f), p);
            } else {
                (void)nxui_text(c, NXUI_TEXT_CAPTION, x, r.y + 57.0f, a.withdrawn ? "Withdrawn by the store"
                                : a.action == STORE_ACT_NEEDS_OS ? "Needs a newer NeolyxOS" : a.app.developer,
                                a.withdrawn ? t->warning : t->text_tertiary, &o);
            }
        }
        draw_button(c, b, &a, HIT_ROW_BUTTON, hot == HIT_ROW_BUTTON && hot_i == i);
        nxframe_rule(c, r.x + PAD, r.y + ROW_H - 1.0f, r.w - 2 * PAD);
    }
}

static float draw_page(nxc_canvas_t *c, const layout_t *l, int hot) {
    const nxui_theme_t *t = nxui_theme();
    store_row_t a;
    if (store_find(g.m, g.page, &a) != 0) { g.page[0] = '\0'; return 0.0f; }
    float x = l->body.x + PAD, w = l->body.w - 2 * PAD, y = l->body.y - g.page_scroll, tx = x + 116.0f;
    nxc_text_opts_t o = { 0 };
    o.max_width = w - 116.0f;
    draw_icon(c, &a, x, y + 4.0f, 96.0f);
    (void)nxui_text(c, NXUI_TEXT_TITLE1, tx, y + 28.0f, a.app.name, t->text_primary, &o);
    (void)nxui_text(c, NXUI_TEXT_BODY, tx, y + 50.0f, a.app.summary, t->text_secondary, &o);
    nxc_rect_t b = page_button(l);
    draw_button(c, b, &a, HIT_BUTTON, hot == HIT_BUTTON);
    float sx = b.x + b.w + 16.0f, sw = x + w - sx;
    const char *why = 0;
    if (a.action == STORE_ACT_BUSY) {
        char s[64];
        float p = progress(s, sizeof(s));
        (void)nxglass_progress(c, nxc_rect(sx, b.y + 4.0f, sw > 240.0f ? 240.0f : sw, 4.0f), p);
        (void)nxui_text(c, NXUI_TEXT_CAPTION, sx, b.y + 24.0f, s, t->text_secondary, 0);
    } else if (a.action == STORE_ACT_NEEDS_OS) why = "Needs a newer NeolyxOS.";
    else if (a.action == STORE_ACT_INSTALLED) why = "Start it from the app drawer.";
    else if (a.action == STORE_ACT_NONE) why = "Cannot be installed now.";
    if (why) (void)nxui_text(c, NXUI_TEXT_FOOTNOTE, sx, b.y + 18.0f, why, t->text_secondary, 0);
    y += 122.0f;
    if (a.withdrawn) {
        y += nxui_text_wrapped(c, NXUI_TEXT_BODY_SEMIBOLD, nxc_rect(x, y, w, 200.0f),
                               a.action == STORE_ACT_UPDATE ? "The store withdrew the version you have. Install the update."
                                                            : "The store withdrew this app. You can keep it, or remove it in the app drawer.",
                               t->warning, 0.0f) + 12.0f;
    }
    if (a.app.description_len) {
        /* The description is not terminated in the file */
        static char text[4096];
        uint32_t n = a.app.description_len < sizeof(text) - 1 ? a.app.description_len : (uint32_t)sizeof(text) - 1;
        while (n < a.app.description_len && n && ((uint8_t)a.app.description[n] & 0xC0) == 0x80) n--;
        for (uint32_t i = 0; i < n; i++) text[i] = a.app.description[i];
        text[n] = '\0';
        y += nxui_text_wrapped(c, NXUI_TEXT_CALLOUT, nxc_rect(x, y, w > 640.0f ? 640.0f : w, 100000.0f), text, t->text_primary, 0.0f) + 18.0f;
    }
    char size[24];
    store_size(a.app.package_size, size, sizeof(size));
    const char *signer = store_signer(g.m, &a.app);
    const char *const rows[7][2] = { { "Version", a.app.version }, { "Installed", a.installed ? a.installed->version : "No" }, { "Size", size },
                                     { "Category", a.app.category }, { "Developer", a.app.developer }, { "Signed by", signer[0] ? signer : "Unknown key" },
                                     { "Permissions", "NeolyxOS shows them before it installs" } };
    (void)nxframe_section(c, x, y, w, "Details");
    y += NXFRAME_SECTION_H;
    for (int i = 0; i < 7; i++) {
        (void)nxframe_ledger_row(c, nxc_rect(x, y, w, NXFRAME_ROW_H), rows[i][0], rows[i][1]);
        y += NXFRAME_ROW_H;
        if (i < 6) nxframe_rule(c, x, y, w);
    }
    return y + g.page_scroll - l->body.y + 20.0f;
}

static float clamp(float v, float max) { return v > max ? (max > 0.0f ? max : 0.0f) : v < 0.0f ? 0.0f : v; }

void store_view_render(desktop_window_t *win, void *ctx) {
    (void)ctx;
    nxc_canvas_t *c = nxui_canvas();
    if (!win || !c || !g.m) return;
    if (win->focused && !g.was_focused && g.frames) store_rescan(g.m);     /* apps may have been removed meanwhile */
    g.was_focused = win->focused;
    /* The first picture comes before the first question to the server */
    if (++g.frames == 2) (void)store_check(g.m);
    if (g.frames > 2) (void)store_tick(g.m);
    else g.frames = g.frames > 1000000 ? 3 : g.frames;
    uint32_t next = g.frames < 3 ? 30 : store_tick_in(g.m);
    if (next) desktop_window_redraw_in(win->id, next);

    layout_t l = layout(win);
    int hot_i, hot = hit(&l, g.mx, g.my, &hot_i);
    const nxui_theme_t *t = nxui_theme();
    (void)nxc_fill_rect(c, l.all, t->window_bg);
    draw_rail(c, &l, hot, hot_i);

    float content = (float)g.m->shown_count * ROW_H;
    if (!g.page[0]) g.list_scroll = clamp(g.list_scroll, content - l.body.h);
    if (nxc_save(c) == NXC_OK) {
        (void)nxc_clip_rect(c, (nxc_irect_t){ (int32_t)l.body.x, (int32_t)l.body.y, (int32_t)l.body.w, (int32_t)l.body.h });
        if (g.page[0]) {
            g.max_scroll = draw_page(c, &l, hot) - l.body.h;
            if (g.page_scroll > clamp(g.max_scroll, 1e9f)) {
                g.page_scroll = clamp(g.page_scroll, g.max_scroll);
                desktop_window_redraw_in(win->id, 1);
            }
        } else {
            draw_list(c, &l, hot, hot_i);
        }
        (void)nxc_restore(c);
    }
    if (g.page[0]) {
        nxc_rect_t b = back_rect(&l);
        (void)nxglass_button(c, b, "Back", NXGLASS_BUTTON_PLAIN, hot == HIT_BACK ? NXGLASS_HOVER : 0);
        (void)nxsym_draw(c, NXSYM_CHEVRON_LEFT, b.x + 14.0f, b.y + 14.0f, 14.0f, t->text_secondary, 1.0f);
    } else {
        const char *title = g.m->updates_only ? "Updates" : g.m->category[0] ? g.m->category : "All Apps";
        (void)nxui_text(c, NXUI_TEXT_TITLE2, l.main.x + PAD, l.all.y + 34.0f, title, t->text_primary, 0);
    }
    (void)nxglass_field(c, l.search, g.m->search, "Search apps", 1, g.search_focus ? NXGLASS_FOCUSED : 0);
    draw_banner(c, &l);
    if (g.m->note_kind != STORE_NOTE_NONE) (void)nxframe_strip(c, l.strip, g.m->note);
    desktop_set_window_place(win->id, g.page[0] ? "App" : g.m->updates_only ? "Updates" : g.m->category[0] ? g.m->category : "All Apps");
}

/* ============ Input ============ */

static void search_changed(char *s) {
    store_set_search(g.m, s);
    g.page[0] = '\0';
    g.list_scroll = 0.0f;
    g.selected = -1;
}

static void select_row(int i, const layout_t *l) {
    int n = g.m->shown_count;
    if (n == 0) return;
    g.selected = i < 0 ? 0 : i >= n ? n - 1 : i;
    float top = (float)g.selected * ROW_H;
    if (top < g.list_scroll) g.list_scroll = top;
    if (top + ROW_H > g.list_scroll + l->body.h) g.list_scroll = top + ROW_H - l->body.h;
}

void store_view_key(desktop_window_t *win, uint8_t sc, uint8_t pressed, void *ctx) {
    (void)ctx;
    char s[STORE_SEARCH_MAX + 2];
    store_row_t r;
    if (!win || !g.m) return;
    if (sc == 0x1D) { g.ctrl = pressed != 0; return; }
    if (!pressed) return;
    layout_t l = layout(win);
    int n = 0;
    while (g.m->search[n]) { s[n] = g.m->search[n]; n++; }
    s[n] = '\0';
    int page_rows = (int)(l.body.h / ROW_H) > 1 ? (int)(l.body.h / ROW_H) - 1 : 1;
    switch (sc) {
    case 0x01:                                              /* Esc */
        if (g.page[0]) g.page[0] = '\0';
        else if (n) { s[0] = '\0'; search_changed(s); }
        else g.search_focus = 0;
        return;
    case 0x48: case 0x50: case 0x49: case 0x51: {           /* up, down, page up, page down */
        int down = sc == 0x50 || sc == 0x51, far = sc == 0x49 || sc == 0x51;
        if (g.page[0]) g.page_scroll = clamp(g.page_scroll + (down ? 1.0f : -1.0f) * (far ? l.body.h * 0.8f : 40.0f), g.max_scroll);
        else select_row(g.selected < 0 && !far ? (down ? 0 : g.m->shown_count - 1) : g.selected + (down ? 1 : -1) * (far ? page_rows : 1), &l);
        return;
    }
    case 0x1C:                                              /* Enter: the page, then its button */
        if (g.page[0]) do_hit(HIT_BUTTON, 0);
        else if (store_row(g.m, g.selected, &r) == 0) show_page(r.app.bundle_id);
        return;
    case 0x0E:                                              /* Backspace */
        if (n) {
            do n--; while (n && ((uint8_t)s[n] & 0xC0) == 0x80);
            s[n] = '\0';
            search_changed(s);
        }
        return;
    default:
        break;
    }
    if (g.ctrl) {
        if (sc == 0x21) g.search_focus = 1;                 /* Ctrl+F */
        return;
    }
    char ch = desktop_key_ascii();
    if (ch < ' ' || ch > '~' || (ch == ' ' && !n) || n >= STORE_SEARCH_MAX) return;
    s[n] = ch;
    s[n + 1] = '\0';
    g.search_focus = 1;
    search_changed(s);
}

void store_view_mouse(desktop_window_t *win, int32_t lx, int32_t ly, uint8_t b, uint8_t pb, void *ctx) {
    (void)ctx;
    if (!win || !g.m) return;
    layout_t l = layout(win);
    int i, what;
    g.mx = (int32_t)l.all.x + lx;
    g.my = (int32_t)l.all.y + ly;
    what = hit(&l, g.mx, g.my, &i);
    if ((b & 1) && !(pb & 1)) {
        g.pressed = what;
        g.pressed_i = i;
        if (what != HIT_SEARCH) g.search_focus = 0;
        else do_hit(what, i);
    } else if (!(b & 1) && (pb & 1)) {
        /* A click counts when it ends where it began */
        int same = what == g.pressed && i == g.pressed_i;
        g.pressed = HIT_NONE;
        if (same && what != HIT_SEARCH) do_hit(what, i);
    }
}

void store_view_scroll(desktop_window_t *win, int32_t lx, int32_t ly, int32_t notches, void *ctx) {
    (void)ctx; (void)lx; (void)ly;
    if (!win || !g.m || notches < -100 || notches > 100) return;
    layout_t l = layout(win);
    float d = (float)notches * 48.0f;
    if (g.page[0]) g.page_scroll = clamp(g.page_scroll + d, g.max_scroll);
    else g.list_scroll = clamp(g.list_scroll + d, (float)g.m->shown_count * ROW_H - l.body.h);
}

/* ============ Life ============ */

void store_view_setup(store_model_t *model) { g.m = model; }

int store_view_open(uint32_t win_id) {
    if (!g.m || !g.m->ops) return -1;
    g.win_id = win_id;
    g.selected = -1;
    g.mx = g.my = -10000;
    g.was_focused = 1;
    return 0;
}

int store_view_close(void) {
    if (g.m) store_close(g.m);              /* stops a download; it goes on next time */
    return 0;
}
