/*
 * NeolyxOS - REOX FFI Bridge Implementation
 * Bridges REOX language to nxrender widget system
 * Copyright (c) 2025 KetiveeAI
 *
 * Two operating modes:
 *   Embedded   - reox_ffi_init() was called by the desktop shell with its
 *                context and window manager.  reox_app_run() registers the
 *                window and returns; the shell's loop renders and dispatches.
 *   Standalone - a platform host (reox_ffi_set_host) supplies framebuffer,
 *                input, present and sleep.  reox_app_run() owns the loop
 *                until reox_app_quit() or the window close control is hit.
 *
 * Every public function validates its arguments and reports a rejected call
 * through reox_ffi_fail(); nothing returns NULL or a default silently.
 */

#include "reox_ffi.h"
#include "nxrender.h"
#include "widgets/container.h"
#include "widgets/slider.h"
#include "widgets/checkbox.h"
#include <string.h>
#include <stdlib.h>

/* ============ Limits ============ */

#define REOX_MAX_DIMENSION   16384
#define REOX_MIN_DIMENSION   1
#define REOX_MAX_TEXT_LEN    4096
#define REOX_MAX_FONT_SIZE   256
#define REOX_MAX_GAP         1024
#define REOX_MAX_GRID_COLS   64
#define REOX_MAX_CHECKBOX_CB 64
#define REOX_FRAME_SLEEP_MS  16
#define REOX_LOG_BUF         256

/* ============ Bridge state ============ */

static uint32_t g_screen_width = 1280;
static uint32_t g_screen_height = 800;
static nx_window_manager_t* g_wm = NULL;
static nx_context_t* g_ctx = NULL;
static bool g_embedded = false;
static bool g_owns_wm = false;

static reox_ffi_host_t g_host;
static bool g_has_host = false;

static volatile bool g_quit_requested = false;
static bool g_running = false;

static void (*g_log_sink)(const char* msg) = NULL;
static char g_last_error[REOX_LOG_BUF];
static uint32_t g_error_count = 0;

static nx_color_t g_desktop_bg = { 18, 18, 22, 255 };

/* vtables of containers created through this bridge (for type checks) */
static const nx_widget_vtable_t* g_vbox_vtable = NULL;
static const nx_widget_vtable_t* g_hbox_vtable = NULL;
static const nx_widget_vtable_t* g_label_vtable = NULL;
static const nx_widget_vtable_t* g_button_vtable = NULL;

/* ============ Diagnostics ============ */

static void reox_log_raw(const char* msg) {
    if (!msg) return;
    if (g_host.log && g_has_host) {
        g_host.log(msg);
    } else if (g_log_sink) {
        g_log_sink(msg);
    }
}

static void append_str(char* dst, size_t cap, size_t* pos, const char* s) {
    if (!dst || !pos || !s) return;
    while (*s && *pos + 1 < cap) {
        dst[(*pos)++] = *s++;
    }
    dst[*pos] = '\0';
}

/* Record and emit a validation failure: "[REOX_FFI] fn: reason". */
static void reox_ffi_fail(const char* fn, const char* reason) {
    char buf[REOX_LOG_BUF];
    size_t pos = 0;
    buf[0] = '\0';
    append_str(buf, sizeof buf, &pos, "[REOX_FFI] ");
    append_str(buf, sizeof buf, &pos, fn ? fn : "?");
    append_str(buf, sizeof buf, &pos, ": ");
    append_str(buf, sizeof buf, &pos, reason ? reason : "error");
    append_str(buf, sizeof buf, &pos, "\n");

    memcpy(g_last_error, buf, pos + 1);
    if (g_error_count < UINT32_MAX) g_error_count++;
    reox_log_raw(buf);
}

void reox_ffi_set_log_sink(void (*sink)(const char* msg)) {
    g_log_sink = sink;
    nxgfx_set_log_sink(sink);          /* NXGFX diagnostics go to the same place */
}

const char* reox_ffi_last_error(void) {
    return g_last_error;
}

uint32_t reox_ffi_error_count(void) {
    return g_error_count;
}

/* ============ Validation helpers ============ */

static bool valid_dimension(int v) {
    return v >= REOX_MIN_DIMENSION && v <= REOX_MAX_DIMENSION;
}

static bool valid_text(const char* s, const char* fn) {
    if (!s) {
        reox_ffi_fail(fn, "text is NULL");
        return false;
    }
    size_t n = 0;
    while (s[n] != '\0') {
        if (++n > REOX_MAX_TEXT_LEN) {
            reox_ffi_fail(fn, "text exceeds REOX_MAX_TEXT_LEN");
            return false;
        }
    }
    return true;
}

static inline nx_point_t nx_point(int32_t x, int32_t y) {
    return (nx_point_t){ x, y };
}
static inline nx_size_t nx_size(uint32_t w, uint32_t h) {
    return (nx_size_t){ w, h };
}
static inline nx_color_t to_nx_color(reox_color_t c) {
    return nx_rgba(c.r, c.g, c.b, c.a);
}

/* ============ Window Functions ============ */

reox_window_t reox_window_create(const char* title, int w, int h) {
    if (!valid_text(title, "reox_window_create")) return NULL;
    if (!valid_dimension(w) || !valid_dimension(h)) {
        reox_ffi_fail("reox_window_create", "width/height out of range");
        return NULL;
    }
    int32_t x = 0, y = 0;
    if ((uint32_t)w < g_screen_width)  x = (int32_t)((g_screen_width - (uint32_t)w) / 2);
    if ((uint32_t)h < g_screen_height) y = (int32_t)((g_screen_height - (uint32_t)h) / 2);
    nx_window_t* win = nx_window_create(title, nx_rect(x, y, (uint32_t)w, (uint32_t)h), NX_WINDOW_RESIZABLE);
    if (!win) {
        reox_ffi_fail("reox_window_create", "nx_window_create failed (out of memory)");
        return NULL;
    }
    return (reox_window_t)win;
}

void reox_window_set_title(reox_window_t win, const char* title) {
    if (!win) { reox_ffi_fail("reox_window_set_title", "window is NULL"); return; }
    if (!valid_text(title, "reox_window_set_title")) return;
    nx_window_set_title((nx_window_t*)win, title);
}

void reox_window_set_size(reox_window_t win, int w, int h) {
    if (!win) { reox_ffi_fail("reox_window_set_size", "window is NULL"); return; }
    if (!valid_dimension(w) || !valid_dimension(h)) {
        reox_ffi_fail("reox_window_set_size", "width/height out of range");
        return;
    }
    nx_window_resize((nx_window_t*)win, nx_size((uint32_t)w, (uint32_t)h));
}

void reox_window_set_position(reox_window_t win, int x, int y) {
    if (!win) { reox_ffi_fail("reox_window_set_position", "window is NULL"); return; }
    if (x < -REOX_MAX_DIMENSION || x > REOX_MAX_DIMENSION ||
        y < -REOX_MAX_DIMENSION || y > REOX_MAX_DIMENSION) {
        reox_ffi_fail("reox_window_set_position", "position out of range");
        return;
    }
    nx_window_move((nx_window_t*)win, nx_point(x, y));
}

void reox_window_set_resizable(reox_window_t win, bool resizable) {
    if (!win) { reox_ffi_fail("reox_window_set_resizable", "window is NULL"); return; }
    nx_window_t* w = (nx_window_t*)win;
    if (resizable) {
        w->flags |= NX_WINDOW_RESIZABLE;
    } else {
        w->flags &= ~NX_WINDOW_RESIZABLE;
    }
}

void reox_window_maximize(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_maximize", "window is NULL"); return; }
    if (!g_wm) { reox_ffi_fail("reox_window_maximize", "no window manager yet (call before reox_app_run)"); return; }
    nx_window_maximize(g_wm, (nx_window_t*)win);
}

void reox_window_minimize(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_minimize", "window is NULL"); return; }
    nx_window_minimize((nx_window_t*)win);
}

void reox_window_restore(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_restore", "window is NULL"); return; }
    nx_window_restore((nx_window_t*)win);
}

void reox_window_fullscreen(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_fullscreen", "window is NULL"); return; }
    nx_window_t* w = (nx_window_t*)win;
    nx_window_move(w, nx_point(0, 0));
    nx_window_resize(w, nx_size(g_screen_width, g_screen_height));
}

void reox_window_center(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_center", "window is NULL"); return; }
    nx_window_t* w = (nx_window_t*)win;
    int32_t x = 0, y = 0;
    if (w->frame.width < g_screen_width)   x = (int32_t)((g_screen_width - w->frame.width) / 2);
    if (w->frame.height < g_screen_height) y = (int32_t)((g_screen_height - w->frame.height) / 2);
    nx_window_move(w, nx_point(x, y));
}

void reox_window_close(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_close", "window is NULL"); return; }
    if (g_wm) nx_wm_remove_window(g_wm, (nx_window_t*)win);
    nx_window_destroy((nx_window_t*)win);
    if (g_running && g_wm && nx_wm_window_count(g_wm) == 0) {
        g_quit_requested = true;
    }
}

const char* reox_window_get_title(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_get_title", "window is NULL"); return ""; }
    const char* t = ((nx_window_t*)win)->title;
    return t ? t : "";
}

int reox_window_get_width(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_get_width", "window is NULL"); return -1; }
    return (int)((nx_window_t*)win)->frame.width;
}

int reox_window_get_height(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_get_height", "window is NULL"); return -1; }
    return (int)((nx_window_t*)win)->frame.height;
}

bool reox_window_is_visible(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_is_visible", "window is NULL"); return false; }
    return ((nx_window_t*)win)->visible;
}

bool reox_window_is_focused(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_is_focused", "window is NULL"); return false; }
    return ((nx_window_t*)win)->focused;
}

void reox_window_set_root(reox_window_t win, reox_widget_t widget) {
    if (!win) { reox_ffi_fail("reox_window_set_root", "window is NULL"); return; }
    if (!widget) { reox_ffi_fail("reox_window_set_root", "widget is NULL"); return; }
    nx_window_set_root_widget((nx_window_t*)win, (nx_widget_t*)widget);
}

reox_widget_t reox_window_take_root(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_take_root", "window is NULL"); return NULL; }
    nx_window_t* w = (nx_window_t*)win;
    nx_widget_t* root = w->root_widget;
    /* Not nx_window_set_root_widget(win, NULL): that destroys the root */
    w->root_widget = NULL;
    w->dirty = true;
    return (reox_widget_t)root;
}

void reox_window_relayout(reox_window_t win) {
    if (!win) { reox_ffi_fail("reox_window_relayout", "window is NULL"); return; }
    nx_window_t* w = (nx_window_t*)win;
    if (w->root_widget) nx_widget_layout(w->root_widget, w->content_rect);
    w->dirty = true;
}

void reox_window_set_background(reox_window_t win, reox_color_t color) {
    if (!win) { reox_ffi_fail("reox_window_set_background", "window is NULL"); return; }
    nx_window_t* w = (nx_window_t*)win;
    w->style.background_color = to_nx_color(color);
    w->dirty = true;
}

/* ============ Button Widget ============ */

reox_button_t reox_button_create(const char* label) {
    if (!valid_text(label, "reox_button_create")) return NULL;
    nx_button_t* btn = nx_button_create(label);
    if (!btn) {
        reox_ffi_fail("reox_button_create", "nx_button_create failed (out of memory)");
        return NULL;
    }
    g_button_vtable = ((nx_widget_t*)btn)->vtable;
    return (reox_button_t)btn;
}

void reox_button_set_label(reox_button_t btn, const char* label) {
    if (!btn) { reox_ffi_fail("reox_button_set_label", "button is NULL"); return; }
    if (!valid_text(label, "reox_button_set_label")) return;
    nx_button_set_label((nx_button_t*)btn, label);
}

void reox_button_set_enabled(reox_button_t btn, bool enabled) {
    if (!btn) { reox_ffi_fail("reox_button_set_enabled", "button is NULL"); return; }
    nx_button_t* b = (nx_button_t*)btn;
    b->base.enabled = enabled;
    if (enabled) {
        nx_widget_clear_state(&b->base, NX_WIDGET_DISABLED);
    } else {
        nx_widget_set_state(&b->base, NX_WIDGET_DISABLED);
    }
}

void reox_button_set_on_click(reox_button_t btn, void (*callback)(void*), void* data) {
    if (!btn) { reox_ffi_fail("reox_button_set_on_click", "button is NULL"); return; }
    if (!callback) { reox_ffi_fail("reox_button_set_on_click", "callback is NULL"); return; }
    nx_button_set_on_click((nx_button_t*)btn, callback, data);
}

void reox_button_set_colors(reox_button_t btn, reox_color_t background, reox_color_t text) {
    if (!btn) { reox_ffi_fail("reox_button_set_colors", "button is NULL"); return; }
    nx_button_t* b = (nx_button_t*)btn;
    nx_button_style_t style = b->style;
    style.background = to_nx_color(background);
    style.text_color = to_nx_color(text);
    /* Derive hover/pressed shades so the state feedback stays visible. */
    uint8_t hr = (uint8_t)(background.r + (255 - background.r) / 6);
    uint8_t hg = (uint8_t)(background.g + (255 - background.g) / 6);
    uint8_t hb = (uint8_t)(background.b + (255 - background.b) / 6);
    style.background_hover = nx_rgba(hr, hg, hb, background.a);
    style.background_pressed = nx_rgba((uint8_t)(background.r * 3 / 4),
                                       (uint8_t)(background.g * 3 / 4),
                                       (uint8_t)(background.b * 3 / 4), background.a);
    nx_button_set_style(b, style);
}

void reox_button_set_font_size(reox_button_t btn, int size) {
    if (!btn) { reox_ffi_fail("reox_button_set_font_size", "button is NULL"); return; }
    if (size < 1 || size > REOX_MAX_FONT_SIZE) { reox_ffi_fail("reox_button_set_font_size", "size out of range"); return; }
    nx_button_t* b = (nx_button_t*)btn;
    nx_button_style_t style = b->style;
    style.font_size = (uint32_t)size;
    nx_button_set_style(b, style);
}

/* ============ Label Widget ============ */

reox_label_t reox_label_create(const char* text) {
    if (!valid_text(text, "reox_label_create")) return NULL;
    nx_label_t* lbl = nx_label_create(text);
    if (!lbl) {
        reox_ffi_fail("reox_label_create", "nx_label_create failed (out of memory)");
        return NULL;
    }
    g_label_vtable = ((nx_widget_t*)lbl)->vtable;
    return (reox_label_t)lbl;
}

void reox_label_set_text(reox_label_t lbl, const char* text) {
    if (!lbl) { reox_ffi_fail("reox_label_set_text", "label is NULL"); return; }
    if (!valid_text(text, "reox_label_set_text")) return;
    nx_label_set_text((nx_label_t*)lbl, text);
}

const char* reox_label_get_text(reox_label_t lbl) {
    if (!lbl) { reox_ffi_fail("reox_label_get_text", "label is NULL"); return ""; }
    const char* t = ((nx_label_t*)lbl)->text;
    return t ? t : "";
}

void reox_label_set_color(reox_label_t lbl, reox_color_t color) {
    if (!lbl) { reox_ffi_fail("reox_label_set_color", "label is NULL"); return; }
    nx_label_t* l = (nx_label_t*)lbl;
    nx_label_style_t style = l->style;
    style.text_color = to_nx_color(color);
    nx_label_set_style(l, style);
}

void reox_label_set_font_size(reox_label_t lbl, int size) {
    if (!lbl) { reox_ffi_fail("reox_label_set_font_size", "label is NULL"); return; }
    if (size < 1 || size > REOX_MAX_FONT_SIZE) { reox_ffi_fail("reox_label_set_font_size", "size out of range"); return; }
    nx_label_t* l = (nx_label_t*)lbl;
    nx_label_style_t style = l->style;
    style.font_size = (uint32_t)size;
    nx_label_set_style(l, style);
}

void reox_label_set_align(reox_label_t lbl, int align) {
    if (!lbl) { reox_ffi_fail("reox_label_set_align", "label is NULL"); return; }
    if (align < 0 || align > 2) { reox_ffi_fail("reox_label_set_align", "align must be 0, 1 or 2"); return; }
    nx_label_t* l = (nx_label_t*)lbl;
    nx_label_style_t style = l->style;
    style.align = (align == 0) ? NX_TEXT_ALIGN_LEFT : (align == 1) ? NX_TEXT_ALIGN_CENTER : NX_TEXT_ALIGN_RIGHT;
    nx_label_set_style(l, style);
}

/* ============ TextField Widget ============ */

reox_textfield_t reox_textfield_create(const char* placeholder) {
    if (!valid_text(placeholder, "reox_textfield_create")) return NULL;
    nx_textfield_t* tf = nx_textfield_create(placeholder);
    if (!tf) {
        reox_ffi_fail("reox_textfield_create", "nx_textfield_create failed (out of memory)");
        return NULL;
    }
    return (reox_textfield_t)tf;
}

void reox_textfield_set_text(reox_textfield_t tf, const char* text) {
    if (!tf) { reox_ffi_fail("reox_textfield_set_text", "textfield is NULL"); return; }
    if (!valid_text(text, "reox_textfield_set_text")) return;
    nx_textfield_set_text((nx_textfield_t*)tf, text);
}

const char* reox_textfield_get_text(reox_textfield_t tf) {
    if (!tf) { reox_ffi_fail("reox_textfield_get_text", "textfield is NULL"); return ""; }
    const char* t = nx_textfield_get_text((nx_textfield_t*)tf);
    return t ? t : "";
}

void reox_textfield_set_placeholder(reox_textfield_t tf, const char* placeholder) {
    if (!tf) { reox_ffi_fail("reox_textfield_set_placeholder", "textfield is NULL"); return; }
    if (!valid_text(placeholder, "reox_textfield_set_placeholder")) return;
    nx_textfield_set_placeholder((nx_textfield_t*)tf, placeholder);
}

void reox_textfield_set_password(reox_textfield_t tf, bool is_password) {
    if (!tf) { reox_ffi_fail("reox_textfield_set_password", "textfield is NULL"); return; }
    nx_textfield_set_password_mode((nx_textfield_t*)tf, is_password);
}

void reox_textfield_set_on_change(reox_textfield_t tf, void (*callback)(const char*, void*), void* data) {
    if (!tf) { reox_ffi_fail("reox_textfield_set_on_change", "textfield is NULL"); return; }
    if (!callback) { reox_ffi_fail("reox_textfield_set_on_change", "callback is NULL"); return; }
    nx_textfield_set_on_change((nx_textfield_t*)tf, callback, data);
}

/* ============ Slider Widget ============ */

reox_slider_t reox_slider_create(float min, float max) {
    if (!(min < max)) {   /* also rejects NaN */
        reox_ffi_fail("reox_slider_create", "min must be less than max");
        return NULL;
    }
    nx_slider_t* slider = nx_slider_create(min, max, min);
    if (!slider) {
        reox_ffi_fail("reox_slider_create", "nx_slider_create failed (out of memory)");
        return NULL;
    }
    return (reox_slider_t)slider;
}

void reox_slider_set_value(reox_slider_t sl, float value) {
    if (!sl) { reox_ffi_fail("reox_slider_set_value", "slider is NULL"); return; }
    if (value != value) { reox_ffi_fail("reox_slider_set_value", "value is NaN"); return; }
    nx_slider_set_value((nx_slider_t*)sl, value);
}

float reox_slider_get_value(reox_slider_t sl) {
    if (!sl) { reox_ffi_fail("reox_slider_get_value", "slider is NULL"); return 0.0f; }
    return nx_slider_get_value((nx_slider_t*)sl);
}

void reox_slider_set_on_change(reox_slider_t sl, void (*callback)(float, void*), void* data) {
    if (!sl) { reox_ffi_fail("reox_slider_set_on_change", "slider is NULL"); return; }
    if (!callback) { reox_ffi_fail("reox_slider_set_on_change", "callback is NULL"); return; }
    nx_slider_set_on_change((nx_slider_t*)sl, callback, data);
}

/* ============ Checkbox Widget ============ */

/*
 * nxrender reports (checkbox*, bool, data); REOX expects (bool, data).
 * A fixed-size registry keyed by checkbox pointer adapts the signature
 * without casting between incompatible function types.
 */
typedef struct {
    nx_checkbox_t* cb;
    void (*callback)(bool, void*);
    void* data;
} reox_checkbox_binding_t;

static reox_checkbox_binding_t g_checkbox_bindings[REOX_MAX_CHECKBOX_CB];

static void reox_checkbox_trampoline(nx_checkbox_t* cb, bool checked, void* user_data) {
    (void)user_data;
    if (!cb) return;
    for (size_t i = 0; i < REOX_MAX_CHECKBOX_CB; i++) {
        if (g_checkbox_bindings[i].cb == cb && g_checkbox_bindings[i].callback) {
            g_checkbox_bindings[i].callback(checked, g_checkbox_bindings[i].data);
            return;
        }
    }
    reox_ffi_fail("reox_checkbox_trampoline", "no binding registered for checkbox");
}

reox_checkbox_t reox_checkbox_create(const char* label) {
    if (!valid_text(label, "reox_checkbox_create")) return NULL;
    nx_checkbox_t* cb = nx_checkbox_create(label);
    if (!cb) {
        reox_ffi_fail("reox_checkbox_create", "nx_checkbox_create failed (out of memory)");
        return NULL;
    }
    return (reox_checkbox_t)cb;
}

void reox_checkbox_set_checked(reox_checkbox_t cb, bool checked) {
    if (!cb) { reox_ffi_fail("reox_checkbox_set_checked", "checkbox is NULL"); return; }
    nx_checkbox_set_checked((nx_checkbox_t*)cb, checked);
}

bool reox_checkbox_is_checked(reox_checkbox_t cb) {
    if (!cb) { reox_ffi_fail("reox_checkbox_is_checked", "checkbox is NULL"); return false; }
    return nx_checkbox_is_checked((nx_checkbox_t*)cb);
}

void reox_checkbox_set_on_change(reox_checkbox_t cb, void (*callback)(bool, void*), void* data) {
    if (!cb) { reox_ffi_fail("reox_checkbox_set_on_change", "checkbox is NULL"); return; }
    if (!callback) { reox_ffi_fail("reox_checkbox_set_on_change", "callback is NULL"); return; }
    nx_checkbox_t* box = (nx_checkbox_t*)cb;
    reox_checkbox_binding_t* slot = NULL;
    for (size_t i = 0; i < REOX_MAX_CHECKBOX_CB; i++) {
        if (g_checkbox_bindings[i].cb == box) { slot = &g_checkbox_bindings[i]; break; }
    }
    if (!slot) {
        for (size_t i = 0; i < REOX_MAX_CHECKBOX_CB; i++) {
            if (g_checkbox_bindings[i].cb == NULL) { slot = &g_checkbox_bindings[i]; break; }
        }
    }
    if (!slot) {
        reox_ffi_fail("reox_checkbox_set_on_change", "checkbox binding table full (REOX_MAX_CHECKBOX_CB)");
        return;
    }
    slot->cb = box;
    slot->callback = callback;
    slot->data = data;
    nx_checkbox_set_on_changed(box, reox_checkbox_trampoline, NULL);
}

/* ============ Layout Containers ============ */

reox_widget_t reox_hstack(int gap) {
    if (gap < 0 || gap > REOX_MAX_GAP) { reox_ffi_fail("reox_hstack", "gap out of range"); return NULL; }
    nx_hbox_t* hbox = nx_hbox_create();
    if (!hbox) { reox_ffi_fail("reox_hstack", "nx_hbox_create failed (out of memory)"); return NULL; }
    nx_hbox_set_gap(hbox, (uint32_t)gap);
    nx_hbox_set_align(hbox, NX_ALIGN_STRETCH);
    g_hbox_vtable = hbox->base.vtable;
    return (reox_widget_t)hbox;
}

reox_widget_t reox_vstack(int gap) {
    if (gap < 0 || gap > REOX_MAX_GAP) { reox_ffi_fail("reox_vstack", "gap out of range"); return NULL; }
    nx_vbox_t* vbox = nx_vbox_create();
    if (!vbox) { reox_ffi_fail("reox_vstack", "nx_vbox_create failed (out of memory)"); return NULL; }
    nx_vbox_set_gap(vbox, (uint32_t)gap);
    nx_vbox_set_align(vbox, NX_ALIGN_STRETCH);
    g_vbox_vtable = vbox->base.vtable;
    return (reox_widget_t)vbox;
}

/* ---- Grid container (equal cells, row-major) ---- */

typedef struct {
    nx_widget_t base;
    uint32_t cols;
    uint32_t gap;
    uint32_t cell_w;
    uint32_t cell_h;
    nx_color_t background;
} reox_grid_widget_t;

static uint32_t grid_rows(const reox_grid_widget_t* g) {
    if (g->base.child_count == 0) return 0;
    return (uint32_t)((g->base.child_count + g->cols - 1) / g->cols);
}

static void grid_render(nx_widget_t* self, nx_context_t* ctx) {
    reox_grid_widget_t* g = (reox_grid_widget_t*)self;
    if (g->background.a > 0) nxgfx_fill_rect(ctx, self->bounds, g->background);
}

static void grid_layout(nx_widget_t* self, nx_rect_t bounds) {
    reox_grid_widget_t* g = (reox_grid_widget_t*)self;
    self->bounds = bounds;
    uint32_t rows = grid_rows(g);
    if (rows == 0) return;
    uint32_t gaps_w = g->gap * (g->cols - 1);
    uint32_t gaps_h = g->gap * (rows - 1);
    uint32_t cw = (bounds.width > gaps_w) ? (bounds.width - gaps_w) / g->cols : 0;
    uint32_t ch = (bounds.height > gaps_h) ? (bounds.height - gaps_h) / rows : 0;
    for (size_t i = 0; i < self->child_count; i++) {
        uint32_t r = (uint32_t)(i / g->cols);
        uint32_t c = (uint32_t)(i % g->cols);
        nx_rect_t cell = {
            bounds.x + (int32_t)(c * (cw + g->gap)),
            bounds.y + (int32_t)(r * (ch + g->gap)),
            cw, ch
        };
        nx_widget_layout(self->children[i], cell);
    }
}

static nx_size_t grid_measure(nx_widget_t* self, nx_size_t available) {
    (void)available;
    reox_grid_widget_t* g = (reox_grid_widget_t*)self;
    uint32_t rows = grid_rows(g);
    if (rows == 0) return (nx_size_t){0, 0};
    return (nx_size_t){
        g->cols * g->cell_w + g->gap * (g->cols - 1),
        rows * g->cell_h + g->gap * (rows - 1)
    };
}

static void grid_destroy(nx_widget_t* self) { free(self); }

static const nx_widget_vtable_t GRID_VTABLE = {
    .render = grid_render, .layout = grid_layout,
    .measure = grid_measure, .handle_event = NULL, .destroy = grid_destroy
};

reox_widget_t reox_grid(int cols, int gap) {
    if (cols < 1 || cols > REOX_MAX_GRID_COLS) { reox_ffi_fail("reox_grid", "cols out of range"); return NULL; }
    if (gap < 0 || gap > REOX_MAX_GAP) { reox_ffi_fail("reox_grid", "gap out of range"); return NULL; }
    reox_grid_widget_t* g = (reox_grid_widget_t*)calloc(1, sizeof(reox_grid_widget_t));
    if (!g) { reox_ffi_fail("reox_grid", "out of memory"); return NULL; }
    nx_widget_init(&g->base, &GRID_VTABLE);
    g->cols = (uint32_t)cols;
    g->gap = (uint32_t)gap;
    g->cell_w = 64;
    g->cell_h = 48;
    g->background = (nx_color_t){0, 0, 0, 0};
    return (reox_widget_t)g;
}

void reox_grid_set_cell_size(reox_widget_t grid, int cell_w, int cell_h) {
    if (!grid) { reox_ffi_fail("reox_grid_set_cell_size", "grid is NULL"); return; }
    nx_widget_t* w = (nx_widget_t*)grid;
    if (w->vtable != &GRID_VTABLE) { reox_ffi_fail("reox_grid_set_cell_size", "widget is not a grid"); return; }
    if (!valid_dimension(cell_w) || !valid_dimension(cell_h)) { reox_ffi_fail("reox_grid_set_cell_size", "cell size out of range"); return; }
    reox_grid_widget_t* g = (reox_grid_widget_t*)grid;
    g->cell_w = (uint32_t)cell_w;
    g->cell_h = (uint32_t)cell_h;
}

void reox_container_add(reox_widget_t container, reox_widget_t child) {
    if (!container) { reox_ffi_fail("reox_container_add", "container is NULL"); return; }
    if (!child) { reox_ffi_fail("reox_container_add", "child is NULL"); return; }
    if (container == child) { reox_ffi_fail("reox_container_add", "cannot add a widget to itself"); return; }
    nx_widget_t* c = (nx_widget_t*)child;
    if (c->parent) { reox_ffi_fail("reox_container_add", "child already has a parent"); return; }
    nx_widget_add_child((nx_widget_t*)container, c);
}

/* Whether `w` is one of the widget kinds this bridge creates and knows how
 * to free: vstack, hstack, grid, label, button. */
static void reox_pointer_tree_gone(const nx_widget_t* top, bool cancel);

static bool reox_known_widget(const nx_widget_t* w) {
    if (!w || !w->vtable) return false;
    return w->vtable == &GRID_VTABLE ||
           (g_vbox_vtable && w->vtable == g_vbox_vtable) ||
           (g_hbox_vtable && w->vtable == g_hbox_vtable) ||
           (g_label_vtable && w->vtable == g_label_vtable) ||
           (g_button_vtable && w->vtable == g_button_vtable);
}

static bool reox_is_container(const nx_widget_t* w) {
    if (!w || !w->vtable) return false;
    return w->vtable == &GRID_VTABLE ||
           (g_vbox_vtable && w->vtable == g_vbox_vtable) ||
           (g_hbox_vtable && w->vtable == g_hbox_vtable);
}

int reox_container_insert(reox_widget_t container, reox_widget_t child, int index) {
    if (!container) { reox_ffi_fail("reox_container_insert", "container is NULL"); return -1; }
    if (!child) { reox_ffi_fail("reox_container_insert", "child is NULL"); return -1; }
    if (container == child) { reox_ffi_fail("reox_container_insert", "cannot add a widget to itself"); return -1; }
    nx_widget_t* p = (nx_widget_t*)container;
    nx_widget_t* c = (nx_widget_t*)child;
    if (!reox_is_container(p)) { reox_ffi_fail("reox_container_insert", "widget is not a container (vstack/hstack/grid)"); return -1; }
    if (c->parent) { reox_ffi_fail("reox_container_insert", "child already has a parent"); return -1; }
    if (index < 0 || (size_t)index > p->child_count) { reox_ffi_fail("reox_container_insert", "index out of range"); return -1; }
    /* The child must not be an ancestor of the container (a cycle) */
    for (const nx_widget_t* a = p->parent; a; a = a->parent) {
        if (a == c) { reox_ffi_fail("reox_container_insert", "child contains the container"); return -1; }
    }
    size_t before = p->child_count;
    nx_widget_add_child(p, c);
    if (p->child_count != before + 1) { reox_ffi_fail("reox_container_insert", "out of memory"); return -1; }
    /* nx_widget_add_child appends: move the new child down to `index` */
    for (size_t i = p->child_count - 1; i > (size_t)index; i--) {
        p->children[i] = p->children[i - 1];
    }
    p->children[index] = c;
    return 0;
}

int reox_container_remove(reox_widget_t container, reox_widget_t child) {
    if (!container) { reox_ffi_fail("reox_container_remove", "container is NULL"); return -1; }
    if (!child) { reox_ffi_fail("reox_container_remove", "child is NULL"); return -1; }
    nx_widget_t* p = (nx_widget_t*)container;
    nx_widget_t* c = (nx_widget_t*)child;
    if (c->parent != p) { reox_ffi_fail("reox_container_remove", "widget is not a child of this container"); return -1; }
    nx_widget_remove_child(p, c);
    if (c->parent != NULL) { reox_ffi_fail("reox_container_remove", "child was not in the container's list"); return -1; }
    reox_pointer_tree_gone(c, true);
    return 0;
}

/* Deepest widget tree reox_widget_destroy walks (it recurses once per level) */
#define REOX_MAX_TREE_DEPTH 64

/* ============ Pointer events ============ */

#define REOX_MAX_POINTER_HANDLERS 256
#define REOX_MAX_POINTER_CAPTURES 16

typedef struct {
    nx_widget_t* widget;      /* NULL: free entry */
    reox_pointer_fn handler;
    void* ctx;
} reox_pointer_handler_t;

/* A press that has not ended: its events go to `widget` */
typedef struct {
    nx_widget_t* widget;      /* NULL: free entry */
    nx_window_t* window;
    uint32_t pointer_id;
    uint32_t source;
} reox_pointer_capture_t;

static reox_pointer_handler_t g_pointer_handlers[REOX_MAX_POINTER_HANDLERS];
static reox_pointer_capture_t g_pointer_captures[REOX_MAX_POINTER_CAPTURES];

static reox_pointer_handler_t* reox_pointer_handler_of(const nx_widget_t* w) {
    for (size_t i = 0; i < REOX_MAX_POINTER_HANDLERS; i++) {
        if (g_pointer_handlers[i].widget == w) return &g_pointer_handlers[i];
    }
    return NULL;
}

static reox_pointer_capture_t* reox_pointer_capture_of(uint32_t pointer_id, uint32_t source) {
    for (size_t i = 0; i < REOX_MAX_POINTER_CAPTURES; i++) {
        reox_pointer_capture_t* cap = &g_pointer_captures[i];
        if (cap->widget && cap->pointer_id == pointer_id && cap->source == source) return cap;
    }
    return NULL;
}

/* Call the handler of `w`, if it still has one. (x, y): content position. */
static bool reox_pointer_deliver(nx_widget_t* w, uint32_t kind, int32_t x, int32_t y,
                                 uint32_t pointer_id, uint32_t source) {
    reox_pointer_handler_t* h = reox_pointer_handler_of(w);
    if (!h || !h->handler) return false;
    reox_pointer_event_t ev;
    ev.kind = kind;
    ev.source = source;
    ev.pointer_id = pointer_id;
    ev.x = x - w->bounds.x;
    ev.y = y - w->bounds.y;
    /* Copied first: the handler may replace or remove itself */
    reox_pointer_fn fn = h->handler;
    void* ctx = h->ctx;
    fn(ctx, &ev);
    return true;
}

static bool reox_widget_in_tree(const nx_widget_t* w, const nx_widget_t* top) {
    for (int depth = 0; w && depth <= REOX_MAX_TREE_DEPTH; depth++, w = w->parent) {
        if (w == top) return true;
    }
    return false;
}

/* `top` and everything in it leave the tree (cancel = true: the widgets
 * stay alive, so a press on them ends with a cancel) or are about to be
 * freed (cancel = false: forget them, their handlers are going away). */
static void reox_pointer_tree_gone(const nx_widget_t* top, bool cancel) {
    for (size_t i = 0; i < REOX_MAX_POINTER_CAPTURES; i++) {
        reox_pointer_capture_t* cap = &g_pointer_captures[i];
        if (!cap->widget || !reox_widget_in_tree(cap->widget, top)) continue;
        nx_widget_t* w = cap->widget;
        uint32_t id = cap->pointer_id, source = cap->source;
        cap->widget = NULL;
        cap->window = NULL;
        if (cancel) reox_pointer_deliver(w, REOX_POINTER_CANCEL, w->bounds.x, w->bounds.y, id, source);
    }
}

/* The innermost widget under (x, y) that has a pointer handler. Follows the
 * same path a mouse event takes: at each level the topmost child that
 * contains the point. */
static nx_widget_t* reox_pointer_target(nx_widget_t* root, int32_t x, int32_t y) {
    nx_widget_t* found = NULL;
    nx_widget_t* w = root;
    nx_point_t p = nx_point(x, y);
    for (int depth = 0; w && depth <= REOX_MAX_TREE_DEPTH; depth++) {
        if (!w->visible || !w->enabled) break;
        if (reox_pointer_handler_of(w)) found = w;
        nx_widget_t* next = NULL;
        for (size_t i = w->child_count; i > 0 && w->children; i--) {
            nx_widget_t* child = w->children[i - 1];
            if (child && nx_rect_contains(child->bounds, p)) { next = child; break; }
        }
        w = next;
    }
    return found;
}

int reox_widget_set_pointer_handler(reox_widget_t widget, reox_pointer_fn handler, void* ctx) {
    if (!widget) { reox_ffi_fail("reox_widget_set_pointer_handler", "widget is NULL"); return -1; }
    nx_widget_t* w = (nx_widget_t*)widget;
    if (!reox_known_widget(w)) {
        reox_ffi_fail("reox_widget_set_pointer_handler", "not a widget this bridge created");
        return -1;
    }
    reox_pointer_handler_t* h = reox_pointer_handler_of(w);
    if (!handler) {
        if (h) { h->widget = NULL; h->handler = NULL; h->ctx = NULL; }
        return 0;
    }
    if (!h) h = reox_pointer_handler_of(NULL);
    if (!h) {
        reox_ffi_fail("reox_widget_set_pointer_handler", "pointer handler table full (REOX_MAX_POINTER_HANDLERS)");
        return -1;
    }
    h->widget = w;
    h->handler = handler;
    h->ctx = ctx;
    return 0;
}

int reox_window_pointer_event(reox_window_t win, uint32_t kind, int32_t x, int32_t y,
                              uint32_t pointer_id, uint32_t source) {
    if (!win) { reox_ffi_fail("reox_window_pointer_event", "window is NULL"); return -1; }
    if (kind > REOX_POINTER_CANCEL) { reox_ffi_fail("reox_window_pointer_event", "unknown kind"); return -1; }
    if (source > REOX_POINTER_SOURCE_PEN) { reox_ffi_fail("reox_window_pointer_event", "unknown source"); return -1; }
    if (x < -REOX_MAX_DIMENSION || x > REOX_MAX_DIMENSION || y < -REOX_MAX_DIMENSION || y > REOX_MAX_DIMENSION) {
        reox_ffi_fail("reox_window_pointer_event", "position out of range");
        return -1;
    }
    nx_window_t* w = (nx_window_t*)win;
    reox_pointer_capture_t* cap = reox_pointer_capture_of(pointer_id, source);

    if (kind == REOX_POINTER_DOWN) {
        if (cap) {
            /* A second press without a release: the first one is over */
            nx_widget_t* old = cap->widget;
            cap->widget = NULL;
            cap->window = NULL;
            reox_pointer_deliver(old, REOX_POINTER_CANCEL, old->bounds.x, old->bounds.y, pointer_id, source);
        }
        nx_widget_t* target = reox_pointer_target(w->root_widget, x, y);
        if (!target) return 0;
        reox_pointer_capture_t* slot = NULL;
        for (size_t i = 0; i < REOX_MAX_POINTER_CAPTURES && !slot; i++) {
            if (!g_pointer_captures[i].widget) slot = &g_pointer_captures[i];
        }
        if (!slot) {
            reox_ffi_fail("reox_window_pointer_event", "too many pointers pressed at once (REOX_MAX_POINTER_CAPTURES)");
            return -1;
        }
        slot->widget = target;
        slot->window = w;
        slot->pointer_id = pointer_id;
        slot->source = source;
        return reox_pointer_deliver(target, REOX_POINTER_DOWN, x, y, pointer_id, source) ? 1 : 0;
    }

    /* Move, release, cancel: only for a press that is being followed */
    if (!cap || cap->window != w) return 0;
    nx_widget_t* target = cap->widget;
    if (kind != REOX_POINTER_MOVE) {
        cap->widget = NULL;
        cap->window = NULL;
    }
    return reox_pointer_deliver(target, kind, x, y, pointer_id, source) ? 1 : 0;
}

/* Check a whole tree before any of it is freed, so that a refused destroy
 * leaves the tree exactly as it was. */
static bool reox_tree_destroyable(const nx_widget_t* w, int depth) {
    if (depth > REOX_MAX_TREE_DEPTH) { reox_ffi_fail("reox_widget_destroy", "widget tree is too deep"); return false; }
    if (!reox_known_widget(w)) { reox_ffi_fail("reox_widget_destroy", "tree holds a widget this bridge did not create"); return false; }
    if (w->child_count > 0 && !w->children) { reox_ffi_fail("reox_widget_destroy", "widget has a child count but no child list"); return false; }
    for (size_t i = 0; i < w->child_count; i++) {
        const nx_widget_t* c = w->children[i];
        if (!c) { reox_ffi_fail("reox_widget_destroy", "widget has a NULL child"); return false; }
        if (c->parent != w) { reox_ffi_fail("reox_widget_destroy", "child does not point back at its parent"); return false; }
        if (!reox_tree_destroyable(c, depth + 1)) return false;
    }
    return true;
}

/* Free a tree, children first. Every widget is reported before it is freed.
 * nx_widget_destroy is not used: it frees only one level of children. */
static void reox_tree_free(nx_widget_t* w, void (*on_free)(reox_widget_t, void*), void* ctx) {
    for (size_t i = 0; i < w->child_count; i++) {
        reox_tree_free(w->children[i], on_free, ctx);
    }
    free(w->children);
    w->children = NULL;
    w->child_count = 0;
    w->child_capacity = 0;
    w->parent = NULL;
    reox_pointer_handler_t* ph = reox_pointer_handler_of(w);
    if (ph) { ph->widget = NULL; ph->handler = NULL; ph->ctx = NULL; }
    if (on_free) on_free((reox_widget_t)w, ctx);
    w->vtable->destroy(w);
}

int reox_widget_destroy(reox_widget_t widget, void (*on_free)(reox_widget_t, void*), void* ctx) {
    if (!widget) { reox_ffi_fail("reox_widget_destroy", "widget is NULL"); return -1; }
    nx_widget_t* w = (nx_widget_t*)widget;
    if (w->parent) { reox_ffi_fail("reox_widget_destroy", "widget is still in a container; remove it first"); return -1; }
    if (!reox_tree_destroyable(w, 0)) return -1;
    reox_pointer_tree_gone(w, false);
    reox_tree_free(w, on_free, ctx);
    return 0;
}

void reox_widget_set_background(reox_widget_t widget, reox_color_t color) {
    if (!widget) { reox_ffi_fail("reox_widget_set_background", "widget is NULL"); return; }
    nx_widget_t* w = (nx_widget_t*)widget;
    nx_color_t c = to_nx_color(color);
    if (w->vtable == &GRID_VTABLE) {
        ((reox_grid_widget_t*)w)->background = c;
        return;
    }
    if (g_vbox_vtable && w->vtable == g_vbox_vtable) { ((nx_vbox_t*)w)->background = c; return; }
    if (g_hbox_vtable && w->vtable == g_hbox_vtable) { ((nx_hbox_t*)w)->background = c; return; }
    reox_ffi_fail("reox_widget_set_background", "widget is not a container (vstack/hstack/grid)");
}

/* ============ Platform host ============ */

int reox_ffi_set_host(const reox_ffi_host_t* host) {
    if (!host) { reox_ffi_fail("reox_ffi_set_host", "host is NULL"); return -1; }
    if (!host->map_framebuffer || !host->poll_input || !host->present || !host->sleep_ms) {
        reox_ffi_fail("reox_ffi_set_host", "map_framebuffer, poll_input, present and sleep_ms are mandatory");
        return -1;
    }
    g_host = *host;
    g_has_host = true;
    return 0;
}

void reox_ffi_init(void* nx_context, void* nx_window_manager, uint32_t w, uint32_t h) {
    if (!nx_context || !nx_window_manager) {
        reox_ffi_fail("reox_ffi_init", "context or window manager is NULL");
        return;
    }
    if (w < REOX_MIN_DIMENSION || w > REOX_MAX_DIMENSION || h < REOX_MIN_DIMENSION || h > REOX_MAX_DIMENSION) {
        reox_ffi_fail("reox_ffi_init", "screen size out of range");
        return;
    }
    g_ctx = (nx_context_t*)nx_context;
    g_wm = (nx_window_manager_t*)nx_window_manager;
    g_screen_width = w;
    g_screen_height = h;
    g_embedded = true;
    g_owns_wm = false;
}

/* ============ Standalone run loop ============ */

typedef struct {
    int32_t x, y;
    uint32_t buttons;
} reox_pointer_t;

static bool point_in_close_control(const nx_window_t* win, nx_point_t p) {
    if (!win || (win->flags & NX_WINDOW_BORDERLESS)) return false;
    int32_t cx = win->frame.x + (int32_t)win->frame.width - 20;
    int32_t cy = win->frame.y + 16;
    int32_t dx = p.x - cx, dy = p.y - cy;
    return (dx * dx + dy * dy) <= (10 * 10);
}

/* Forward an event to the focused window's root widget in local coordinates. */
static void dispatch_to_focused(nx_event_t* ev) {
    if (!g_wm || !g_wm->focused || !g_wm->focused->root_widget) return;
    nx_window_t* win = g_wm->focused;
    if (!win->visible) return;
    nx_event_t local = *ev;
    local.pos.x -= win->content_rect.x;
    local.pos.y -= win->content_rect.y;
    nx_widget_handle_event(win->root_widget, &local);
}

/* The mouse as a pointer (id 0). `win`: the window pressed on, NULL for a
 * move or release, which go to the window the press is captured in.
 * `pos` is a screen position; widgets get it relative to the content, as
 * for mouse events. */
static void mouse_pointer_event(nx_window_t* win, uint32_t kind, nx_point_t pos) {
    if (!win) {
        reox_pointer_capture_t* cap = reox_pointer_capture_of(0, REOX_POINTER_SOURCE_MOUSE);
        if (!cap) return;
        win = cap->window;
    }
    (void)reox_window_pointer_event((reox_window_t)win, kind, pos.x - win->content_rect.x,
                                    pos.y - win->content_rect.y, 0, REOX_POINTER_SOURCE_MOUSE);
}

static void handle_host_event(const reox_ffi_input_event_t* in, reox_pointer_t* ptr) {
    nx_event_t ev;
    memset(&ev, 0, sizeof ev);

    switch (in->type) {
    case REOX_INPUT_MOUSE_MOVE:
    case REOX_INPUT_MOUSE_BUTTON:
    case REOX_INPUT_POINTER_ABS: {
        bool moved;
        if (in->type == REOX_INPUT_POINTER_ABS) {
            /* Windowed: content-local, and outside the window while a
             * button is held there, so it is not clamped */
            if (in->x < -REOX_MAX_DIMENSION || in->x > REOX_MAX_DIMENSION ||
                in->y < -REOX_MAX_DIMENSION || in->y > REOX_MAX_DIMENSION) {
                reox_ffi_fail("reox_app_run", "host delivered a pointer position out of range");
                break;
            }
            moved = in->x != ptr->x || in->y != ptr->y;
            ptr->x = in->x;
            ptr->y = in->y;
        } else {
            int64_t nx = (int64_t)ptr->x + in->dx;
            int64_t ny = (int64_t)ptr->y + in->dy;
            if (nx < 0) nx = 0;
            if (ny < 0) ny = 0;
            if (nx >= (int64_t)g_screen_width)  nx = (int64_t)g_screen_width - 1;
            if (ny >= (int64_t)g_screen_height) ny = (int64_t)g_screen_height - 1;
            ptr->x = (int32_t)nx;
            ptr->y = (int32_t)ny;
            moved = in->dx != 0 || in->dy != 0 || in->type == REOX_INPUT_MOUSE_MOVE;
        }
        ev.pos = nx_point(ptr->x, ptr->y);

        if (moved) {
            ev.type = NX_EVENT_MOUSE_MOVE;
            if (!nx_wm_handle_event(g_wm, &ev)) dispatch_to_focused(&ev);
            mouse_pointer_event(NULL, REOX_POINTER_MOVE, ev.pos);
        }

        uint32_t was = ptr->buttons & 1u;
        uint32_t now = in->buttons & 1u;
        if (now && !was) {
            nx_window_t* hit = nx_wm_window_at(g_wm, ev.pos);
            if (hit && point_in_close_control(hit, ev.pos)) {
                reox_log_raw("[REOX_FFI] window close control activated\n");
                g_quit_requested = true;
            } else {
                ev.type = NX_EVENT_MOUSE_DOWN;
                ev.button = NX_MOUSE_LEFT;
                bool taken = nx_wm_handle_event(g_wm, &ev);
                /* Not for a press that started a title bar drag */
                if (hit && !(taken && g_wm->dragging)) mouse_pointer_event(hit, REOX_POINTER_DOWN, ev.pos);
            }
        } else if (!now && was) {
            ev.type = NX_EVENT_MOUSE_UP;
            ev.button = NX_MOUSE_LEFT;
            if (!nx_wm_handle_event(g_wm, &ev)) dispatch_to_focused(&ev);
            mouse_pointer_event(NULL, REOX_POINTER_UP, ev.pos);
        }
        ptr->buttons = in->buttons;
        break;
    }
    case REOX_INPUT_KEY:
        ev.type = in->pressed ? NX_EVENT_KEY_DOWN : NX_EVENT_KEY_UP;
        ev.keycode = in->keycode ? in->keycode : in->scancode;
        if (in->keycode >= 32 && in->keycode < 127) {
            ev.text[0] = (char)in->keycode;
            ev.text[1] = '\0';
        }
        ev.pos = nx_point(ptr->x, ptr->y);
        if (g_wm->focused && g_wm->focused->root_widget) {
            nx_widget_handle_event(g_wm->focused->root_widget, &ev);
        }
        break;
    case REOX_INPUT_CLOSE:
        reox_log_raw("[REOX_FFI] window close requested\n");
        g_quit_requested = true;
        break;
    default:
        reox_ffi_fail("reox_app_run", "host delivered unknown input event type");
        break;
    }
}

static void render_frame(void* framebuffer, reox_pointer_t* ptr) {
    nxgfx_clear(g_ctx, g_desktop_bg);
    nx_wm_render(g_wm);
    nxgfx_present(g_ctx);
    if (g_host.set_cursor) g_host.set_cursor(ptr->x, ptr->y, true);
    if (g_host.present(framebuffer) != 0) {
        reox_ffi_fail("reox_app_run", "host present failed");
    }
}

/* Windowed: the window is the whole buffer, without chrome. */
static void windowed_fit(nx_window_t* win, uint32_t w, uint32_t h) {
    win->flags |= NX_WINDOW_BORDERLESS;
    win->flags &= ~(NX_WINDOW_MINIMIZED | NX_WINDOW_MAXIMIZED);
    win->frame = nx_rect(0, 0, w, h);
    win->content_rect = win->frame;
    if (win->root_widget) nx_widget_layout(win->root_widget, win->content_rect);
    win->dirty = true;
}

/* Windowed: switch drawing to the buffer a RESIZE event carries.
 * Returns the new buffer, or NULL (logged; the loop stops). */
static void* windowed_resize(const reox_ffi_input_event_t* in, nx_window_t* win) {
    if (!in->framebuffer || !valid_dimension((int)in->width) || !valid_dimension((int)in->height) ||
        in->pitch < in->width * 4u) {
        reox_ffi_fail("reox_app_run", "host delivered an invalid RESIZE buffer");
        return NULL;
    }
    nx_context_t* ctx = nxgfx_init(in->framebuffer, in->width, in->height, in->pitch);
    if (!ctx) {
        reox_ffi_fail("reox_app_run", "nxgfx_init failed for the resized buffer");
        return NULL;
    }
    nxgfx_destroy(g_ctx);
    g_ctx = ctx;
    g_wm->ctx = ctx;
    g_screen_width = in->width;
    g_screen_height = in->height;
    g_wm->screen_width = in->width;
    g_wm->screen_height = in->height;
    windowed_fit(win, in->width, in->height);
    return in->framebuffer;
}

/* Windowed: render after input or a resize, sleep otherwise. */
static void windowed_loop(void* fb, nx_window_t* win, reox_pointer_t* ptr) {
    bool dirty = true;
    while (!g_quit_requested) {
        if (dirty) {
            render_frame(fb, ptr);
            dirty = false;
        }
        reox_ffi_input_event_t ev;
        memset(&ev, 0, sizeof ev);
        int got;
        if (g_host.wait_event) {
            got = g_host.wait_event(&ev, REOX_WAIT_FOREVER);
        } else {
            got = g_host.poll_input(&ev);
            if (got == 0) g_host.sleep_ms(REOX_FRAME_SLEEP_MS);
        }
        uint32_t guard = 0;
        while (got > 0 && guard++ < 256 && !g_quit_requested) {
            if (ev.type == REOX_INPUT_RESIZE) {
                void* nfb = windowed_resize(&ev, win);
                if (!nfb) { g_quit_requested = true; break; }
                fb = nfb;
            } else {
                handle_host_event(&ev, ptr);
            }
            dirty = true;
            memset(&ev, 0, sizeof ev);
            got = g_host.poll_input(&ev);
        }
        if (got < 0) {
            reox_ffi_fail("reox_app_run", "host input failed; stopping");
            break;
        }
    }
}

void reox_app_run(reox_window_t main_window) {
    if (!main_window) { reox_ffi_fail("reox_app_run", "main window is NULL"); return; }
    nx_window_t* win = (nx_window_t*)main_window;

    if (g_embedded) {
        if (!g_wm) { reox_ffi_fail("reox_app_run", "embedded mode without window manager"); return; }
        nx_window_show(win);
        nx_wm_add_window(g_wm, win);
        nx_wm_focus_window(g_wm, win);
        return;
    }

    if (g_running) { reox_ffi_fail("reox_app_run", "already running"); return; }
    if (!g_has_host) {
        reox_ffi_fail("reox_app_run", "no platform host registered (reox_ffi_set_host) and not embedded");
        return;
    }

    uint32_t fb_w = 0, fb_h = 0, fb_pitch = 0;
    void* fb = g_host.map_framebuffer(&fb_w, &fb_h, &fb_pitch);
    if (!fb || fb_w < REOX_MIN_DIMENSION || fb_h < REOX_MIN_DIMENSION ||
        fb_w > REOX_MAX_DIMENSION || fb_h > REOX_MAX_DIMENSION || fb_pitch < fb_w * 4) {
        reox_ffi_fail("reox_app_run", "host returned an invalid framebuffer");
        return;
    }
    g_screen_width = fb_w;
    g_screen_height = fb_h;

    g_ctx = nxgfx_init(fb, fb_w, fb_h, fb_pitch);
    if (!g_ctx) { reox_ffi_fail("reox_app_run", "nxgfx_init failed"); return; }
    g_wm = nx_wm_create(g_ctx);
    if (!g_wm) {
        reox_ffi_fail("reox_app_run", "nx_wm_create failed");
        nxgfx_destroy(g_ctx);
        g_ctx = NULL;
        return;
    }
    g_owns_wm = true;
    g_wm->screen_width = fb_w;
    g_wm->screen_height = fb_h;

    if (g_host.windowed) {
        /* The window server draws the chrome; the window fills its buffer */
        windowed_fit(win, fb_w, fb_h);
    } else {
        /* Re-centre now that the real screen size is known. */
        reox_window_center(win);
    }
    nx_window_show(win);
    nx_wm_add_window(g_wm, win);
    nx_wm_focus_window(g_wm, win);

    reox_pointer_t ptr = { (int32_t)(fb_w / 2), (int32_t)(fb_h / 2), 0 };
    if (g_host.windowed) { ptr.x = -1; ptr.y = -1; }    /* not over the window yet */
    g_quit_requested = false;
    g_running = true;
    reox_log_raw(g_host.windowed ? "[REOX_FFI] windowed loop start\n" : "[REOX_FFI] standalone loop start\n");

    if (g_host.windowed) windowed_loop(fb, win, &ptr);

    while (!g_host.windowed && !g_quit_requested) {
        reox_ffi_input_event_t ev;
        int polled;
        uint32_t guard = 0;
        while ((polled = g_host.poll_input(&ev)) > 0 && guard++ < 256) {
            handle_host_event(&ev, &ptr);
        }
        if (polled < 0) {
            reox_ffi_fail("reox_app_run", "host input poll failed; stopping");
            break;
        }
        render_frame(fb, &ptr);
        g_host.sleep_ms(REOX_FRAME_SLEEP_MS);
    }

    reox_log_raw(g_host.windowed ? "[REOX_FFI] windowed loop end\n" : "[REOX_FFI] standalone loop end\n");
    g_running = false;

    /* Windows still registered are owned by the caller; detach without destroying. */
    while (g_wm->windows) nx_wm_remove_window(g_wm, g_wm->windows);
    nx_wm_destroy(g_wm);
    g_wm = NULL;
    nxgfx_destroy(g_ctx);
    g_ctx = NULL;
    g_owns_wm = false;
}

void reox_app_quit(void) {
    g_quit_requested = true;
    if (!g_running && !g_embedded) {
        reox_log_raw("[REOX_FFI] reox_app_quit called before reox_app_run; next run exits immediately\n");
    }
}

/* ============ Utility ============ */

void reox_print(const char* text) {
    if (!valid_text(text, "reox_print")) return;
    reox_log_raw(text);
}
