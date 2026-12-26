/*
 * NeolyxOS REOX SDK - NxUI
 *
 * The REOX-visible UI API.  REOX (reoxc 1.1.x) can express `int`, `float`,
 * `bool` and `string` in `extern fn` signatures but no pointers or function
 * types, so NxUI exposes nxrender through validated 64-bit integer handles
 * and routes button activity to exported REOX hook functions.
 *
 * Declare in REOX exactly as:
 *     extern fn nxui_label_create(text: string) -> int;
 * (`int` is int64_t, `float` is double, `string` is const char*.)
 *
 * Handles: 0 is never valid.  Every call checks the handle's slot, kind and
 * generation; a stale or foreign handle is rejected and logged.
 *
 * Events: a button or window is given a handler function and an integer
 * token, and NxUI calls handler(token, ...) when the event happens:
 *     extern fn nxui_button_on_click(button: int, handler: fn(int), token: int) -> int;
 *     extern fn nxui_window_on_key(window: int, handler: fn(int, int), token: int) -> int;
 * REOX applications normally import the `nxui` module (sdk/modules/nxui.rx),
 * which keeps the application's actions in a table and uses the token
 * as the index, so an action may use variables from around it.
 *
 * Older hooks the application may export instead (all optional; they will be
 * removed once Calculator no longer uses them):
 *     pub fn rx_ui_on_action(action: int) -> void;   button with that action id clicked
 *     pub fn rx_ui_on_key(key: int) -> void;         ASCII key pressed in the window
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NXUI_H
#define NXUI_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int64_t nxui_handle_t;

/* Event handlers. `token` is the value given at registration, unchanged. */
typedef void (*nxui_click_handler_t)(int64_t token);
typedef void (*nxui_key_handler_t)(int64_t token, int64_t key);
typedef void (*nxui_resize_handler_t)(int64_t token, int64_t width, int64_t height);
typedef void (*nxui_update_handler_t)(int64_t token);
typedef void (*nxui_pointer_handler_t)(int64_t token, int64_t kind, int64_t x, int64_t y,
                                       int64_t pointer_id, int64_t source);

/* Diagnostics */
void nxui_log(const char* message);
int64_t nxui_error_count(void);

/* Window */
nxui_handle_t nxui_window_create(const char* title, int64_t width, int64_t height);
/* Make `widget` the content of the window. The widget must not be in a
 * container or be the root of another window. A root the window had before
 * is destroyed with everything in it (see nxui_widget_destroy). Not allowed
 * inside a click handler. 0, or -1 (logged). */
int64_t nxui_window_set_root(nxui_handle_t window, nxui_handle_t widget);
/* Size of the window's content in pixels, or -1 (logged) for a bad handle.
 * Before nxui_run this is the size asked for at creation. */
int64_t nxui_window_width(nxui_handle_t window);
int64_t nxui_window_height(nxui_handle_t window);
/* Call handler(token, width, height) when nxui_run first shows the window
 * and after every change of its size. It runs outside event dispatch, like
 * the update handler, and is followed by it. 0, or -1 (logged) for a bad
 * handle, a NULL handler or a negative token. */
int64_t nxui_window_on_resize(nxui_handle_t window, nxui_resize_handler_t handler, int64_t token);
int64_t nxui_window_set_background(nxui_handle_t window, int64_t rgb);
/* Let the user resize (and tile) the window; windows are not resizable by
 * default. Call before nxui_run. 0, or -1 for a bad handle. */
int64_t nxui_window_set_resizable(nxui_handle_t window, bool resizable);
/* Call handler(token, key) for every ASCII key pressed while nxui_run shows
 * this window. A window with a handler no longer reaches rx_ui_on_key.
 * 0, or -1 (logged) for a bad handle, a NULL handler or a negative token. */
int64_t nxui_window_on_key(nxui_handle_t window, nxui_key_handler_t handler, int64_t token);

/* Containers */
nxui_handle_t nxui_vstack(int64_t gap);
nxui_handle_t nxui_hstack(int64_t gap);
nxui_handle_t nxui_grid(int64_t cols, int64_t gap);
int64_t nxui_grid_set_cell_size(nxui_handle_t grid, int64_t cell_w, int64_t cell_h);
int64_t nxui_add(nxui_handle_t container, nxui_handle_t child);
int64_t nxui_widget_set_background(nxui_handle_t widget, int64_t rgb);

/* Label */
nxui_handle_t nxui_label_create(const char* text);
int64_t nxui_label_set_text(nxui_handle_t label, const char* text);
/* current text; "" (and a logged error) for an invalid handle */
const char* nxui_label_get_text(nxui_handle_t label);
int64_t nxui_label_set_font_size(nxui_handle_t label, int64_t size);
int64_t nxui_label_set_color(nxui_handle_t label, int64_t rgb);
/* align: 0 left, 1 center, 2 right */
int64_t nxui_label_set_align(nxui_handle_t label, int64_t align);

/* Button */
nxui_handle_t nxui_button_create(const char* label);
/* Older form: a click calls the exported hook rx_ui_on_action(action_id). */
int64_t nxui_button_set_action(nxui_handle_t button, int64_t action_id);
/* Call handler(token) when the button is clicked. The newest of
 * nxui_button_on_click and nxui_button_set_action wins.
 * 0, or -1 (logged) for a bad handle, a NULL handler or a negative token. */
int64_t nxui_button_on_click(nxui_handle_t button, nxui_click_handler_t handler, int64_t token);
int64_t nxui_button_set_colors(nxui_handle_t button, int64_t bg_rgb, int64_t fg_rgb);
int64_t nxui_button_set_font_size(nxui_handle_t button, int64_t size);

/* Pointer events: one shape for mouse, touch and pen
 *
 * nxui_widget_on_pointer(widget, handler, token): call
 * handler(token, kind, x, y, pointer_id, source) for presses on `widget`
 * (a label, a button, a stack or a grid).
 *   kind        NXUI_POINTER_DOWN, _MOVE, _UP or _CANCEL
 *   x, y        position relative to the widget's top left corner, in pixels
 *   pointer_id  tells fingers apart; 0 for the mouse
 *   source      NXUI_POINTER_MOUSE, _TOUCH or _PEN
 *
 * A press goes to the innermost widget under the pointer that has a handler.
 * That widget then gets every move and the release of that pointer, also
 * outside its bounds (x, y may be negative or past its size). A press ends
 * with UP, or with CANCEL when the widget is taken out of its container
 * while pressed. Moves without a press are not reported. Handlers only
 * observe: a button under the pointer still gets its click.
 *
 * The handler runs during event dispatch, like a click handler: the widget
 * tree must not be changed in it. One handler per widget; a second call
 * replaces the first. The handler goes away when the widget is destroyed.
 * Today the mouse is the only source NeolyxOS delivers.
 * 0, or -1 (logged) for a bad handle, a window, a NULL handler or a
 * negative token. */
#define NXUI_POINTER_DOWN   0
#define NXUI_POINTER_MOVE   1
#define NXUI_POINTER_UP     2
#define NXUI_POINTER_CANCEL 3
#define NXUI_POINTER_MOUSE  0
#define NXUI_POINTER_TOUCH  1
#define NXUI_POINTER_PEN    2
int64_t nxui_widget_on_pointer(nxui_handle_t widget, nxui_pointer_handler_t handler, int64_t token);

/* Changing the widget tree while the application runs
 *
 * A click handler runs while the renderer walks the widget tree, so the
 * tree must keep its shape there: nxui_insert, nxui_remove,
 * nxui_widget_destroy and nxui_window_set_root are refused (logged, -1)
 * inside a click handler. Do them in the update handler:
 *
 * nxui_on_update(handler, token): handler(token) is called after the events
 * of a turn have been handled (clicks, keys, a resize) and before the window
 * is drawn again. No other handler is running then. One handler for the
 * application; a second call replaces it. 0, or -1 (logged) for a NULL
 * handler or a negative token.
 */
int64_t nxui_on_update(nxui_update_handler_t handler, int64_t token);
/* Put `child` at position `index` (0..number of children) of `container`.
 * The child must not be in a container or be a window's root. */
int64_t nxui_insert(nxui_handle_t container, nxui_handle_t child, int64_t index);
/* Take `child` out of `container`. The child stays alive with everything in
 * it, and may be inserted again or destroyed. */
int64_t nxui_remove(nxui_handle_t container, nxui_handle_t child);
/* Free a widget and everything in it. It must not be in a container
 * (remove it first) or be a window's root. Its handle and the handles of
 * all widgets in it stop being valid: using one afterwards is refused as a
 * stale handle. Their slots are free for new widgets. */
int64_t nxui_widget_destroy(nxui_handle_t widget);

/* Application
 *
 * nxui_run shows the window in its own window on the desktop's window
 * server (libnxwindow): the server draws the title bar and close button,
 * the app's widgets fill the content. It returns when the user closes the
 * window, after nxui_quit(), or at once (with a logged error) when no window
 * server is reachable. Returns the number of bridge errors during the run,
 * or -1 for a bad handle. An idle app draws nothing. */
int64_t nxui_run(nxui_handle_t window);
void nxui_quit(void);

/*
 * Text formatting.  Returned strings live in a ring of NXUI_FMT_SLOTS static
 * buffers: each result stays valid until NXUI_FMT_SLOTS further formatting
 * calls have been made.  Copy with nxui_label_set_text before that.
 */
#define NXUI_FMT_SLOTS 8
#define NXUI_FMT_LEN   64

/* value with up to `max_decimals` (0..15) fractional digits, trailing zeros trimmed;
 * NaN -> "NaN", infinities -> "Infinity"/"-Infinity", |v| >= 1e18 -> d.ddde+NN */
const char* nxui_format_number(double value, int64_t max_decimals);
/* exact rendering of a typed number: mantissa / 10^frac_digits, with an
 * explicit trailing "." when show_dot is set and frac_digits is 0 */
const char* nxui_format_input(int64_t mantissa, int64_t frac_digits, bool show_dot, bool negative);
const char* nxui_concat(const char* a, const char* b);

/* Hooks exported by the REOX application (weak; absent hooks are reported once). */
void rx_ui_on_action(int64_t action) __attribute__((weak));
void rx_ui_on_key(int64_t key) __attribute__((weak));

#ifdef __cplusplus
}
#endif
#endif /* NXUI_H */
