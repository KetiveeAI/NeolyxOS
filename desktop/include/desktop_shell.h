/*
 * NeolyxOS Desktop Shell
 * 
 * macOS-inspired desktop shell with:
 *   - Menu bar at top
 *   - Dock at bottom
 *   - Window compositor
 *   - Mouse cursor
 * 
 * Uses nxgfx_kdrv for framebuffer access (as a CLIENT).
 * Theme/appearance settings from nxappearance.h
 * 
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NEOLYX_DESKTOP_SHELL_H
#define NEOLYX_DESKTOP_SHELL_H

#include <stdint.h>
#include "nxappearance.h"

/* ============ Colors — Vajra Design Language ============ */
/* NOTE: Theme-dependent colors should use nxappearance_get() at runtime */

/* Desktop gradient wallpaper base */
#define DESKTOP_BG_TOP      0xFF070B14  /* Deep dark navy */
#define DESKTOP_BG_BOT      0xFF142038  /* Dark blue-gray */
#define DESKTOP_BG_COLOR    0xFF070B14  /* Solid fallback */

/* Glassmorphism effects — frosted surface overlays */
#define GLASS_DOCK          0x400D1424  /* Dark surface at 25% opacity */
#define GLASS_WIDGET        0x70142038  /* Elevated surface at 44% opacity */
#define GLASS_SEARCH        0x400D1424  /* Dark surface at 25% opacity */
#define GLASS_BORDER        0x301F3050  /* Border tone at 19% opacity */

/* Text colors */
#define COLOR_TEXT_WHITE    0xFFF0F4FF  /* Off-white, primary text */
#define COLOR_TEXT_DIM      0xFF8CA0C0  /* Muted blue-gray, secondary text */
#define COLOR_TEXT_BRIGHT   0xFFD0D8E8  /* Mid-tone for emphasis */

/* Window & UI element colors */
#define MENUBAR_BG_COLOR    0xE00D1424  /* Dark surface glass */
#define MENUBAR_TEXT_COLOR  0xFFF0F4FF  /* Off-white */
#define DOCK_BG_COLOR       GLASS_DOCK
#define DOCK_ITEM_BG        0x60142038  /* Elevated surface at 38% */
#define CURSOR_COLOR        0xFFF0F4FF  /* Off-white */
#define WINDOW_BG_COLOR     0xFF0D1424  /* Dark surface */
#define WINDOW_TITLE_COLOR  0xFF142038  /* Elevated surface */
#define WINDOW_BORDER_COLOR 0xFF1F3050  /* Border tone */
#define WINDOW_TEXT_COLOR   0xFFE0E0E0

/* ============ Layout Constants ============ */
/* NOTE: Dock settings (icon size, height) come from nxappearance_get()->dock_* */

#define MENUBAR_HEIGHT      24
#define DOCK_HEIGHT         58        /* Base height, adjusted by icon size */
#define DOCK_ICON_SIZE      48        /* Default, use nxappearance_get()->dock_icon_size */
#define DOCK_PADDING        6
#define CURSOR_SIZE         16
#define WIDGET_RADIUS       15

/* ============ Desktop State ============ */

typedef struct {
    /* Framebuffer info */
    uint32_t *framebuffer;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    
    /* Mouse state */
    int32_t mouse_x;
    int32_t mouse_y;
    uint8_t mouse_buttons;
    
    /* Desktop elements */
    uint8_t menubar_visible;
    uint8_t dock_visible;
    
    /* Active window count */
    uint32_t window_count;
    
    /* Is running */
    uint8_t running;
} desktop_state_t;

/* ============ Window Structure ============ */

#define MAX_WINDOWS 16
#define WINDOW_TITLE_MAX 64
#define WINDOW_PLACE_MAX 48

typedef struct desktop_shell_window {
    uint32_t id;
    char title[WINDOW_TITLE_MAX];
    /* Where the app is ("Network", "Documents"); shown after the title as
     * "App / Place" by the Neolyx frame. Empty when the app sets none. */
    char place[WINDOW_PLACE_MAX];
    
    /* Bounds */
    int32_t x, y;
    uint32_t width, height;
    
    /* State */
    uint8_t visible;
    uint8_t focused;
    uint8_t minimized;
    uint8_t dragging;
    
    /* Z-order (higher = on top) */
    uint8_t z_order;

    /* Set for windows the user may not resize (no edge resize, tiling or
     * zoom); see desktop_set_window_resizable. */
    uint8_t no_resize;
    
    /* Content render callback */
    void (*render_content)(struct desktop_shell_window *win, void *ctx);
    void *render_ctx;
    
    /* Keyboard handler callback (optional) */
    void (*key_handler)(struct desktop_shell_window *win, uint8_t scancode,
                        uint8_t pressed, void *ctx);
    void *key_ctx;

    /* Content mouse handler (optional). Local coordinates: (0,0) is the
     * top-left of the content area below the title bar. */
    void (*mouse_handler)(struct desktop_shell_window *win, int32_t lx, int32_t ly,
                          uint8_t buttons, uint8_t prev_buttons, void *ctx);
    void *mouse_ctx;

    /* Content scroll-wheel handler (optional). (lx, ly) is the pointer in
     * content-local coordinates; notches > 0 scrolls the content down
     * (toward its end), already adjusted for the natural-scrolling pref. */
    void (*scroll_handler)(struct desktop_shell_window *win, int32_t lx, int32_t ly,
                           int32_t notches, void *ctx);
    void *scroll_ctx;

    uint32_t cursor;            /* desktop_set_window_cursor */
    uint64_t input_ms;          /* last key or button event sent to the window, 0 = none
                                 * (clipboard rule, see desktop_clipboard_set_text) */
} desktop_window_t;

/* ============ Desktop API ============ */

/**
 * desktop_init - Initialize the desktop shell
 * 
 * @fb_addr: Framebuffer physical address
 * @width: Screen width
 * @height: Screen height  
 * @pitch: Framebuffer pitch in bytes
 * 
 * Returns: 0 on success, -1 on error
 */
int desktop_init(uint64_t fb_addr, uint32_t width, uint32_t height, uint32_t pitch);

/**
 * desktop_run - Run the desktop event loop
 * 
 * Does not return until desktop is terminated.
 */
void desktop_run(void);

/**
 * desktop_shutdown - Shutdown the desktop shell
 */
void desktop_shutdown(void);

/* ============ Window Management ============ */

/**
 * desktop_create_window - Create a new window
 * 
 * @title: Window title
 * @x, y: Initial position
 * @width, height: Window size
 * 
 * Returns: Window ID, or 0 on error
 */
uint32_t desktop_create_window(const char *title, int32_t x, int32_t y, 
                               uint32_t width, uint32_t height);

/**
 * desktop_destroy_window - Destroy a window
 */
int desktop_destroy_window(uint32_t window_id);

/**
 * desktop_focus_window - Bring window to front
 */
void desktop_focus_window(uint32_t window_id);

/**
 * desktop_set_window_place - Set the place shown after the window title
 *
 * @window_id: Window ID
 * @place: Short place name (copied, truncated to WINDOW_PLACE_MAX - 1),
 *         or NULL / "" to show the app name alone
 */
void desktop_set_window_place(uint32_t window_id, const char *place);

/**
 * desktop_set_window_render - Set window content render callback
 */
void desktop_set_window_render(uint32_t window_id, 
                               void (*callback)(desktop_window_t *win, void *ctx),
                               void *ctx);

/**
 * desktop_set_window_key_handler - Set keyboard handler for a window
 */
void desktop_set_window_key_handler(uint32_t window_id,
                                    void (*handler)(desktop_window_t *win, 
                                                    uint8_t scancode, 
                                                    uint8_t pressed, 
                                                    void *ctx),
                                    void *ctx);

/**
 * desktop_set_window_mouse_handler - Set content-area mouse handler for a window
 */
void desktop_set_window_mouse_handler(uint32_t window_id,
                                      void (*handler)(desktop_window_t *win,
                                                      int32_t lx, int32_t ly,
                                                      uint8_t buttons,
                                                      uint8_t prev_buttons,
                                                      void *ctx),
                                      void *ctx);

/**
 * desktop_set_window_scroll_handler - Set content-area scroll-wheel handler
 */
void desktop_set_window_scroll_handler(uint32_t window_id,
                                       void (*handler)(desktop_window_t *win,
                                                       int32_t lx, int32_t ly,
                                                       int32_t notches,
                                                       void *ctx),
                                       void *ctx);

/* ============ Window queries (for dock, task manager, Stage) ============ */

/* Window slot i (0..MAX_WINDOWS-1); NULL when the slot is empty. */
const desktop_window_t *desktop_window_slot(int i);
/* Id of the focused window, 0 if none. */
uint32_t desktop_focused_window_id(void);
/* Restore (if minimized) and focus a window. Returns 0, or -1 if unknown. */
int desktop_activate_window(uint32_t window_id);
/* Start a built-in app that is its own program (/apps/...) with arg as
 * argv[1] (may be NULL). 0 started, 1 not such an app, -1 failed (the user
 * was told). */
int desktop_start_app_with(const char *name, const char *arg);
/* 1 if pid is a process the shell started for disk app name (e.g. "Path")
 * and its identity is still trusted (see desktop_app_claim_pid), else 0. */
int desktop_app_started_pid(const char *name, uint32_t pid);
/* App policy id (nxpolicy.h) of a process the shell started: its program
 * path ("/apps/Calculator"), or NULL when the shell did not start pid. The
 * window server uses it; a window title is never trusted for this. */
const char *desktop_app_id_for_pid(uint32_t pid);

/* 1 while a program under @folder (no trailing '/') that the shell started
 * is known to run: it holds a window or a bus connection, or was started
 * within the last 15 seconds. */
int desktop_app_runs_under(const char *folder);
/* A connection from pid opened / closed (window server, message bus). An
 * app's id is trusted only while it holds a connection, or for a short
 * time after the shell started it; see desktop_shell.c. */
/* Start a program and remember its PID as that program's app id (the
 * path, at most 63 bytes). disk_app: index of the built-in disk app, or -1.
 * Returns the PID, -2 when too many started programs are still running
 * (nothing was started), or -1. */
int desktop_spawn_tracked(const char *path, char *const argv[], int disk_app);
void desktop_app_claim_pid(uint32_t pid);
void desktop_app_release_pid(uint32_t pid);
/* Animated close, as the close button does. Returns 0, or -1 if unknown. */
int desktop_close_window(uint32_t window_id);

/* ============ Window server support (desktop/shell/nxserver) ============ */

/* Rename a window. Returns 0, or -1 if unknown. */
int desktop_set_window_title(uint32_t window_id, const char *title);

/* Allow or forbid user resizing (edges, tiling, zoom). Default: allowed. */
void desktop_set_window_resizable(uint32_t window_id, int resizable);

/* Fit a requested content size the way desktop_create_window will: inside
 * the work area, at least 120x60. */
void desktop_fit_window_size(uint32_t *width, uint32_t *height);

typedef struct {
    uint32_t width, height;         /* content size */
    int32_t  content_x, content_y;  /* content top-left on screen */
    uint8_t  focused, minimized, visible;
    uint8_t  maximized, tiled;
    uint8_t  settled;               /* no move/resize animation running */
} desktop_window_info_t;

/* Current geometry and state of a window. Returns 0, or -1 if unknown. */
int desktop_window_info(uint32_t window_id, desktop_window_info_t *out);

/*
 * The pixels (x, y, w, h) of window_id's content changed (content-local
 * coordinates, (0, 0) = top-left below the title bar). The next frame
 * redraws that part of the screen, clipped to the content area. Nothing
 * happens for an unknown, hidden or minimized window; while the window
 * animates the whole screen is redrawn anyway.
 */
void desktop_damage_window_content(uint32_t window_id, int32_t x, int32_t y, uint32_t w, uint32_t h);

/*
 * Redraw policy for windows whose content the shell draws (app views):
 * such a window is redrawn when the shell sees activity (input, a running
 * nxui animation, a window change), when a frame redraws the part of the
 * screen it covers, when it asked for it here, and at least once every
 * DESKTOP_VIEW_REFRESH_MS. Content that changes on its own (a blinking
 * caret, a refresh timer, a message that expires) asks for its next redraw
 * from its render callback: delay_ms after now (0 = the next frame tick).
 * The earliest request wins; a request is used up by the redraw it causes,
 * so a view that keeps changing asks again each time it draws. Nothing
 * happens for an unknown window or one whose content a client draws.
 */
#define DESKTOP_VIEW_REFRESH_MS 1000u
void desktop_window_redraw_in(uint32_t window_id, uint32_t delay_ms);

/*
 * The window whose content area is under the pointer, or 0 (title bar, no
 * window, or a shell overlay such as the app drawer or a menu is open).
 * *mx, *my receive the pointer on screen, *lx, *ly the content-local
 * position (any pointer may be NULL).
 */
uint32_t desktop_pointer_window(int32_t *mx, int32_t *my, int32_t *lx, int32_t *ly);

/* Mouse buttons held now (bit 0 left, bit 1 right, bit 2 middle). */
uint8_t desktop_mouse_buttons(void);

/* ============ Cursor shape and text clipboard ============ */
/*
 * The same rules for the shell's own windows and for client windows
 * (window protocol 1.3). Spec: docs/desktop/proposals/
 * display-security-and-protocol-1.1.md, B1 and B2.
 */

/* Shape of the pointer over the window's content: NXUI_CURSOR_*
 * (nxui_cursor.h; the same values as NXW_CURSOR_*). A new window has the
 * arrow. An unknown window or shape is ignored. */
void desktop_set_window_cursor(uint32_t window_id, uint32_t shape);

/*
 * Put bytes bytes of UTF-8 text without NUL on the clipboard. Allowed only
 * for the window with the keyboard focus, within a second of a key or button
 * event it got: call it from the key or mouse handler. 0, or a negative
 * errno: -1 not allowed (EPERM), -22 bad text or length (EINVAL, at most
 * 1 MiB), -12 no memory (ENOMEM). In a view run by the view host 0 means the
 * request was sent; a refusal then comes through its server_error.
 */
int desktop_clipboard_set_text(uint32_t window_id, const char *text, uint32_t bytes);

/*
 * Ask for the clipboard's text, under the same rule. fn gets it once: before
 * this returns inside the desktop, later in a view run by the view host.
 * text is valid UTF-8 without NUL and is NOT NUL-terminated; it is valid
 * only during the call. bytes 0: the clipboard is empty. Returns 0 when fn
 * was or will be called, else a negative errno and fn is not called.
 */
typedef void (*desktop_clipboard_fn)(uint32_t window_id, const char *text, uint32_t bytes, void *ctx);
int desktop_clipboard_get_text(uint32_t window_id, desktop_clipboard_fn fn, void *ctx);

/* ============ Keyboard ============ */

/* The character the input driver decoded for the key being dispatched
 * right now (Shift and Caps Lock applied), or 0 for keys without one.
 * Only meaningful inside a key handler. */
char desktop_key_ascii(void);

/* Modifiers held now: 0x1 Shift, 0x2 Ctrl, 0x4 Alt, 0x8 NX (the same bits
 * as NXW_MOD_* in sdk/nxwindow/nxwin_proto.h). */
uint8_t desktop_key_modifiers(void);

/* ============ Display ============ */

/* Night Mode warmth 0 (off) .. 1 (full). Values are clamped. */
void  desktop_set_night_mode(float strength);
float desktop_get_night_mode(void);

/* ============ Drawing Helpers ============ */

/**
 * desktop_fill_rect - Fill a rectangle
 */
void desktop_fill_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color);

/**
 * desktop_draw_rect - Draw rectangle outline
 */
void desktop_draw_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color);

/**
 * desktop_draw_text - Draw text at position
 */
void desktop_draw_text(int32_t x, int32_t y, const char *text, uint32_t color);

/**
 * desktop_draw_cursor - Draw mouse cursor
 */
void desktop_draw_cursor(int32_t x, int32_t y);

/* ============ Input Handling ============ */

/**
 * desktop_handle_mouse - Handle mouse input event
 */
void desktop_handle_mouse(int32_t dx, int32_t dy, uint8_t buttons);

/**
 * desktop_handle_scroll - Handle a scroll-wheel event
 *
 * @notches: wheel notches from the input event; > 0 = wheel turned toward
 *           the user. Delivered to the window under the pointer.
 */
void desktop_handle_scroll(int32_t notches);

/**
 * desktop_handle_key - Handle keyboard input event
 */
void desktop_handle_key(uint8_t scancode, uint8_t pressed);

#endif /* NEOLYX_DESKTOP_SHELL_H */
