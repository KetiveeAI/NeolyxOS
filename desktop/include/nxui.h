/*
 * NeolyxOS - NXUI: desktop shell visual layer
 *
 * The design system every shell component draws with: one frame canvas
 * backed by a double-buffered surface, the system typefaces, a semantic
 * color/material/elevation theme for dark and light appearance, the
 * wallpaper (and its pre-blurred copy used by frosted materials), a
 * userspace cursor and time/easing helpers. Built on NXCanvas
 * (nxcanvas.h) and the vector icon set (nxicons.h).
 *
 * Frame lifecycle (desktop_shell.c owns it):
 *   nxui_frame_begin()            reset canvas state, draw wallpaper
 *   ... components draw into nxui_canvas() in z-order ...
 *   nxui_frame_end(mx, my)        draw cursor, flip backbuffer to screen
 *
 * Component rule: never write framebuffer pixels directly. Draw through
 * the canvas returned by nxui_canvas(); restore any state you push
 * (nxc_save/nxc_restore must balance within a component's render call).
 *
 * Window content callbacks run with the canvas translated so (0, 0) is
 * the top-left of the window's content area and clipped (with the
 * window's rounded bottom corners) to that area.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NXUI_H
#define NXUI_H

#include <stdint.h>
#include "nxcanvas.h"
#include "nxicons.h"
#include "nx_fb.h"          /* nx_fb_rect_t (kernel public header) */

/* ============ Lifecycle ============ */

/* Map the framebuffer, allocate the backbuffer, initialize NXCanvas,
 * load the embedded system fonts, build the wallpaper and its blurred
 * copy, and initialize the icon cache. Logs every step. */
nxc_status_t nxui_init(void);

/* The same toolkit for an app process that draws one window through the
 * window server (desktop/viewhost): no framebuffer, no wallpaper, no
 * cursor. The backbuffer is max_width x max_height (the window's largest
 * size); the caller copies it into the window buffer. Never touches the
 * screen or the cursor. */
nxc_status_t nxui_init_app(uint32_t max_width, uint32_t max_height);

/* Start a frame: resets canvas state and draws the wallpaper. */
void nxui_frame_begin(void);
/* Finish a frame: draws the cursor at (cursor_x, cursor_y) and presents
 * the backbuffer through the kernel flip syscall. */
nxc_status_t nxui_frame_end(int32_t cursor_x, int32_t cursor_y);

/*
 * Damage-driven frames (desktop_shell.c): a frame is drawn as one or more
 * passes, each with the canvas clipped to one damaged rectangle, then the
 * damaged rectangles are presented. Pixels outside every pass keep the
 * previous frame, so a component must draw the same pixels whenever it is
 * drawn with the same state.
 *
 *   nxui_pass_begin(r, first)   reset canvas, clip to r, wallpaper in r;
 *                               first = 0 makes nxui_frame_dt() 0 so the
 *                               same frame drawn again does not animate
 *   ... components draw ...
 *   nxui_draw_cursor(r, mx, my) cursor, clipped to r (after every pass)
 *   nxui_present(rects, n)      fb.flip_rects (n = 0: whole frame)
 *
 * Returns 1, or 0 when r is empty after clamping to the screen.
 */
int nxui_pass_begin(int32_t x, int32_t y, int32_t w, int32_t h, int first_pass);
void nxui_draw_cursor(int32_t x, int32_t y, int32_t w, int32_t h, int32_t cursor_x, int32_t cursor_y);
nxc_status_t nxui_present(const nx_fb_rect_t *rects, uint32_t count);
/* A tick drew nothing: keeps the next nxui_frame_dt() at one tick. */
void nxui_frame_skipped(void);
/* Screen rect the cursor's picture covers with its hot spot at (x, y), in
 * the shape shown now; empty while it is hidden. */
nxc_irect_t nxui_cursor_bounds(int32_t cursor_x, int32_t cursor_y);
/*
 * Hardware cursor (NXGPU G3.3). nxui_hw_cursor: 1 while the kernel's
 * hardware cursor shows the cursor; nxui_draw_cursor then draws nothing and
 * a pointer move or shape change needs no damage. nxui_cursor_update: call
 * every tick with the pointer position and the shape to show (NXUI_CURSOR_*,
 * nxui_cursor.h; the kernel ignores repeats), before nxui_cursor_bounds and
 * nxui_draw_cursor, which use that shape; returns 1 when the
 * hardware cursor has just gone (the display fell back), and the caller
 * must damage the cursor box so it is drawn into the next frame.
 */
int nxui_hw_cursor(void);
int nxui_cursor_update(int32_t cursor_x, int32_t cursor_y, uint32_t shape);
/*
 * 1 if an nxui_approach or nxui_spring_step since the last call has not
 * settled (the frame loop then keeps drawing), and clears the flag.
 * nxui_motion_note sets it for animations driven some other way.
 */
int nxui_motion_take(void);
void nxui_motion_note(void);
/* Debug builds only (DESKTOP_DAMAGE_VERIFY): render into another buffer of
 * the same size. Returns the previous pixels, or NULL. */
uint32_t *nxui_retarget(uint32_t *pixels);

/* The frame canvas (valid after nxui_init). */
nxc_canvas_t *nxui_canvas(void);
int32_t nxui_width(void);
int32_t nxui_height(void);

/* Seconds since nxui_init (monotonic, millisecond resolution). */
float nxui_time(void);
/* Milliseconds until floor(nxui_time() * steps_per_s) next changes, e.g.
 * the next flip of a caret drawn when (int)(nxui_time() * 1.8f) % 2 == 0.
 * Includes a 2 ms margin past the boundary. At least 1; 1000 when
 * steps_per_s is not a positive number (or above 1000). */
uint32_t nxui_ms_to_next_step(float steps_per_s);
/* Seconds elapsed since the previous nxui_frame_begin (clamped 0..0.1). */
float nxui_frame_dt(void);

/* ============ Appearance & theme ============ */

typedef enum {
    NXUI_APPEARANCE_DARK  = 0,
    NXUI_APPEARANCE_LIGHT = 1
} nxui_appearance_t;

typedef struct {
    nxui_appearance_t appearance;

    /* Text */
    nxc_color_t text_primary;
    nxc_color_t text_secondary;
    nxc_color_t text_tertiary;
    nxc_color_t text_on_accent;

    /* Accents and status */
    nxc_color_t accent;
    nxc_color_t accent_pressed;
    nxc_color_t destructive;
    nxc_color_t success;
    nxc_color_t warning;

    /* Lines and controls */
    nxc_color_t separator;          /* hairlines between groups */
    nxc_color_t highlight;          /* 1px top highlight on raised glass */
    nxc_color_t control_fill;       /* buttons/tiles at rest */
    nxc_color_t control_fill_hover;
    nxc_color_t control_fill_pressed;
    nxc_color_t control_fill_on;    /* toggles that are on (accent based) */
    nxc_color_t selection;          /* selected row/item background */

    /* Materials (frosted glass) */
    nxc_material_t mat_menubar;
    nxc_material_t mat_dock;
    nxc_material_t mat_popover;     /* control center, menus, notifications */
    nxc_material_t mat_hud;         /* volume/brightness OSD */
    nxc_material_t mat_widget;      /* desktop widgets (clock) */
    nxc_material_t mat_sidebar;     /* window sidebars */

    /* Windows */
    nxc_color_t window_bg;
    nxc_color_t window_titlebar;
    nxc_color_t window_titlebar_inactive;
    nxc_color_t window_border;      /* 1px outline, low alpha */
    nxc_color_t traffic_close;
    nxc_color_t traffic_minimize;
    nxc_color_t traffic_zoom;
    nxc_color_t traffic_inactive;

    /* Shadow color (alpha is scaled per elevation) */
    nxc_color_t shadow;

    /* Geometry */
    float radius_window;            /* 12 */
    float radius_popover;           /* 14 */
    float radius_dock;              /* 22 */
    float radius_widget;            /* 20 */
    float radius_control;           /* 8 */
    float menubar_height;           /* 28 */
} nxui_theme_t;

const nxui_theme_t *nxui_theme(void);
nxui_appearance_t nxui_appearance(void);
void nxui_set_appearance(nxui_appearance_t appearance);

/* ============ Typography ============ */

/*
 * The NX Sans family (resources/fonts, see nxsans-manifest.json):
 *   Regular 400 (NXSans-Text), Medium 500 (NXSans-UI), Semibold 600
 *   (NXSans-Display), Bold 700, Italic 400 and NX Sans Mono 400.
 * DISPLAY and SEMIBOLD are the same face: the Semibold cut is the one the
 * system uses for large display text. Every face falls back to NX Sans
 * Mono (box drawing, technical symbols) and Mono falls back to Regular,
 * so missing glyphs resolve before .notdef. All faces are listed in the
 * font registry (nxfont_registry.h) as families "NX Sans" and
 * "NX Sans Mono".
 */
typedef enum {
    NXUI_FONT_REGULAR  = 0,   /* NX Sans Text      400 */
    NXUI_FONT_MEDIUM   = 1,   /* NX Sans UI        500 */
    NXUI_FONT_BOLD     = 2,   /* NX Sans Bold      700 */
    NXUI_FONT_DISPLAY  = 3,   /* NX Sans Display   600 (large sizes) */
    NXUI_FONT_MONO     = 4,   /* NX Sans Mono      400 */
    NXUI_FONT_SEMIBOLD = 5,   /* NX Sans Semibold  600 (same face as DISPLAY) */
    NXUI_FONT_ITALIC   = 6,   /* NX Sans Italic    400 */
    NXUI_FONT_COUNT
} nxui_font_id_t;

/* Text styles (font, size px, tracking px) - the type scale. */
typedef enum {
    NXUI_TEXT_CAPTION = 0,   /* Regular 11 */
    NXUI_TEXT_FOOTNOTE,      /* Regular 12 */
    NXUI_TEXT_BODY,          /* Regular 13 */
    NXUI_TEXT_BODY_MEDIUM,   /* Medium  13 */
    NXUI_TEXT_MENU,          /* Medium  13.5 (menu bar items) */
    NXUI_TEXT_MENU_BOLD,     /* Bold    13.5 (menu bar app name) */
    NXUI_TEXT_HEADLINE,      /* Bold    13 */
    NXUI_TEXT_TITLE3,        /* Medium  15 */
    NXUI_TEXT_TITLE2,        /* Bold    17 */
    NXUI_TEXT_TITLE1,        /* Bold    22 */
    NXUI_TEXT_LARGE_TITLE,   /* Bold    28 */
    NXUI_TEXT_CLOCK,         /* Display 56, tight tracking (widgets, lock screen) */
    NXUI_TEXT_MONO,          /* Mono    12.5 */
    NXUI_TEXT_SUBHEADLINE,   /* Semibold 12 (section headers, chips) */
    NXUI_TEXT_CALLOUT,       /* Regular 15 (secondary content) */
    NXUI_TEXT_BODY_SEMIBOLD, /* Semibold 13 */
    NXUI_TEXT_BODY_ITALIC,   /* Italic  13 */
    NXUI_TEXT_DISPLAY,       /* Display 40, tight tracking (hero numbers, specimens) */
    NXUI_TEXT_MONO_SMALL,    /* Mono    11 (code points, hex) */
    NXUI_TEXT_COUNT
} nxui_text_style_t;

typedef struct {
    nxui_font_id_t font;
    float          size;
    float          tracking;
} nxui_type_t;

const nxc_font_t *nxui_font(nxui_font_id_t id);
nxui_type_t nxui_type(nxui_text_style_t style);
/* Registry id of a system face (0 when not registered). */
uint32_t nxui_font_registry_id(nxui_font_id_t id);

/* Draw text in a style at a baseline. opts may be NULL. */
nxc_status_t nxui_text(nxc_canvas_t *c, nxui_text_style_t style, float x, float baseline_y,
                       const char *utf8, nxc_color_t color, const nxc_text_opts_t *opts);
float nxui_text_width(nxui_text_style_t style, const char *utf8);
/* Ascent/descent in px for the style (positive numbers). */
float nxui_text_ascent(nxui_text_style_t style);
float nxui_text_descent(nxui_text_style_t style);
/* Draw text vertically centered (on cap height) in rect, aligned per align,
 * truncated with an ellipsis to the rect width. */
nxc_status_t nxui_text_in_rect(nxc_canvas_t *c, nxui_text_style_t style, nxc_rect_t r,
                               const char *utf8, nxc_color_t color, nxc_align_t align);
/* Recommended baseline-to-baseline distance for the style (px, whole). */
float nxui_text_line_height(nxui_text_style_t style);

/*
 * Word-wrapped text in a rect: breaks at spaces (and hard breaks at
 * '\n'), splits words wider than the rect, starts at the top of r and
 * stops at its bottom; the last visible line ends with an ellipsis when
 * text remains. line_height <= 0 uses nxui_text_line_height. Returns the
 * height used (px). Also measures without drawing when c is NULL.
 */
float nxui_text_wrapped(nxc_canvas_t *c, nxui_text_style_t style, nxc_rect_t r,
                        const char *utf8, nxc_color_t color, float line_height);

/* The same for any face and size (font manager specimens, user fonts). */
float nxui_text_wrapped_font(nxc_canvas_t *c, const nxc_font_t *font, float px, nxc_rect_t r,
                             const char *utf8, nxc_color_t color, float line_height);

/* ============ Surfaces, materials, elevation ============ */

/* Draw a frosted material panel (backdrop blur of the wallpaper + tint +
 * grain + highlight) in a rounded rect. */
nxc_status_t nxui_material(nxc_canvas_t *c, nxc_rect_t r, float radius,
                           const nxc_material_t *m);

/* Standard soft shadows: 0 = none, 1 = control, 2 = popover/dock,
 * 3 = inactive window, 4 = active window. Draw before the surface. */
nxc_status_t nxui_elevation(nxc_canvas_t *c, nxc_rect_t r, float radius, int32_t level);

/*
 * A frosted panel with its shadow in one call, cached: the wallpaper is
 * static, so the rendered pixels of a panel that does not move are
 * identical every frame. Up to NXUI_PANEL_CACHE_SLOTS distinct panels
 * (keyed by integer rect, radius, material and elevation) are kept and
 * blitted; a panel that moves or resizes re-renders and replaces its
 * slot. Fractional rects are rounded to whole pixels. Use this for the
 * menu bar, widgets, dock, popovers and sheets; use nxui_material() for
 * panels that animate every frame.
 */
#define NXUI_PANEL_CACHE_SLOTS 16
/* Pixel memory the panel cache may hold in total; a panel that does not fit
 * evicts the least recently used slots, and one larger than the whole
 * budget is drawn uncached. */
#define NXUI_PANEL_CACHE_BYTES (16u * 1024u * 1024u)
nxc_status_t nxui_panel(nxc_canvas_t *c, nxc_rect_t r, float radius,
                        const nxc_material_t *m, int32_t elevation);

/*
 * Optional decoration baked into a cached panel: called once when the
 * slot is (re)rendered, after the shadow and material, with r in the
 * slot canvas' coordinates. It must draw only inside r (plus at most the
 * shadow margin), depend only on (r, radius, key) and the current
 * appearance, and balance nxc_save/nxc_restore. The (decor, key) pair is
 * part of the cache key. NXGlass uses this for rim light, sheen and
 * inner glow so static glass costs one blit per frame.
 */
typedef nxc_status_t (*nxui_panel_decor_fn)(nxc_canvas_t *c, nxc_rect_t r, float radius,
                                            uint32_t key);
nxc_status_t nxui_panel_ex(nxc_canvas_t *c, nxc_rect_t r, float radius,
                           const nxc_material_t *m, int32_t elevation,
                           nxui_panel_decor_fn decor, uint32_t decor_key);

/* Panel cache counters since boot (for frame-cost measurements). */
void nxui_panel_stats(uint32_t *hits, uint32_t *misses);

/* The wallpaper and its pre-blurred copy (same size as the screen). */
const nxc_surface_t *nxui_wallpaper(void);
const nxc_surface_t *nxui_wallpaper_blurred(void);
/* The desktop's wallpaper for a picture of it: the real one in the desktop,
 * a small copy made on first use in an app. NULL when it cannot be made. */
const nxc_surface_t *nxui_wallpaper_preview(void);

/* ============ Motion ============ */

/* Critically damped spring toward target; call once per frame with dt.
 * stiffness ~ 300, damping ~ 2*sqrt(stiffness) for no overshoot. */
typedef struct { float value, velocity; } nxui_spring_t;
void nxui_spring_step(nxui_spring_t *s, float target, float stiffness, float damping, float dt);
/* Move value toward target with exponential smoothing (time constant tau s). */
float nxui_approach(float value, float target, float tau, float dt);
float nxui_ease_out_cubic(float t);
float nxui_ease_in_out_cubic(float t);

#endif /* NXUI_H */
