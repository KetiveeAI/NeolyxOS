/*
 * NeolyxOS window protocol, version 1.3 (nxserver <-> apps)
 *
 * Spec: docs/desktop/proposals/nxserver-window-protocol.md (1.0 approved by
 * the project owner on 2026-11-01; 1.1 shell open approved 2026-11-10;
 * 1.2 window list for Task Manager approved 2026-12-07; 1.3 cursor shapes and
 * text clipboard approved 2026-12-22, spec Part B of
 * docs/desktop/proposals/display-security-and-protocol-1.1.md).
 * libnxwindow (week 4) is the supported way to speak it; this header is the
 * wire format both sides compile against.
 *
 * Versions: the client sends its minor in HELLO and WELCOME answers with
 * min(client minor, server minor), the negotiated minor. A 1.1 request on a
 * connection that negotiated 1.0 is an unknown op (a protocol violation);
 * the server sends 1.1 events only to clients that negotiated 1.1. The same
 * holds for 1.2: a 1.1 client never sees a 1.2 op, and a 1.2 client talking
 * to a 1.1 server gets minor 1 in WELCOME and must not send 1.2 requests;
 * and for 1.3.
 *
 * Transport: an app calls port.connect("nx.display") and gets a channel.
 * Every message is exactly one channel message holding exactly one of the
 * structs below, little-endian, with hdr.len equal to sizeof(that struct).
 * NXW_OP_BUF_ATTACH, NXW_OP_CLIP_SET and an NXW_OP_CLIP_DATA with text carry
 * exactly one shared-memory handle; every other message carries none.
 *
 * Fixed-width types only and no other includes, so the same header serves
 * the desktop, libnxwindow, the REOX runtime and test programs.
 *
 * FROZEN for protocol 1.x: numbers, values and struct layouts never change.
 * New requests or events come as a new minor version; a server refuses ops
 * it does not know, so an old server fails cleanly.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXWIN_PROTO_H
#define NEOLYX_NXWIN_PROTO_H

#include <stdint.h>

/* ============ Version, names and limits ============ */

#define NXW_PROTO_MAJOR        1
#define NXW_PROTO_MINOR        3

#define NXW_PORT_NAME          "nx.display"

#define NXW_TITLE_MAX          64          /* bytes of UTF-8 including the NUL */
#define NXW_DAMAGE_MAX         16          /* rectangles per COMMIT */
#define NXW_SIZE_MAX           4096        /* window and buffer width/height */
#define NXW_STRIDE_MAX         16384       /* bytes per buffer row */
#define NXW_WINDOWS_PER_CLIENT 8
#define NXW_WINDOWS_TOTAL      16          /* shared with the shell's own windows */
#define NXW_CLIENTS_MAX        16
#define NXW_PATH_MAX           256         /* SHELL_OPEN / OPEN_PATH path, NUL included (1.1) */

#define NXW_CLIP_MAX           (1024u * 1024u)  /* clipboard text in bytes (1.3) */
#define NXW_CLIP_INPUT_MS      1000u       /* clipboard use: at most this long after a key or
                                              button event reached the window (1.3) */

/* WIN_SET_CURSOR shapes (1.3) */
#define NXW_CURSOR_DEFAULT     0u          /* arrow */
#define NXW_CURSOR_TEXT        1u          /* I-beam */
#define NXW_CURSOR_POINTER     2u          /* hand, for links */
#define NXW_CURSOR_CROSSHAIR   3u
#define NXW_CURSOR_MOVE        4u
#define NXW_CURSOR_WAIT        5u
#define NXW_CURSOR_RESIZE_EW   6u
#define NXW_CURSOR_RESIZE_NS   7u
#define NXW_CURSOR_RESIZE_NWSE 8u
#define NXW_CURSOR_RESIZE_NESW 9u
#define NXW_CURSOR_NOT_ALLOWED 10u
#define NXW_CURSOR_HIDDEN      11u         /* only while the window has the focus */
#define NXW_CURSOR_COUNT       12u

/* WIN_CREATE x and y: let the server place the window */
#define NXW_POS_AUTO           ((int32_t)(-2147483647 - 1))

/* WIN_CREATE flags (all other bits must be 0) */
#define NXW_WIN_RESIZABLE      0x1u

/* CONFIGURE state bits */
#define NXW_STATE_MAXIMIZED    0x1u
#define NXW_STATE_TILED        0x2u
#define NXW_STATE_ACTIVE       0x4u

/* POINTER kind */
#define NXW_PTR_MOTION         1u
#define NXW_PTR_BUTTON         2u
#define NXW_PTR_ENTER          3u
#define NXW_PTR_LEAVE          4u
#define NXW_PTR_WHEEL          5u

/* POINTER buttons (bit set = held) */
#define NXW_BUTTON_LEFT        0x1u
#define NXW_BUTTON_RIGHT       0x2u
#define NXW_BUTTON_MIDDLE      0x4u

/* KEY modifiers (bit set = held when the key event happened) */
#define NXW_MOD_SHIFT          0x1u
#define NXW_MOD_CTRL           0x2u
#define NXW_MOD_ALT            0x4u
#define NXW_MOD_NX             0x8u

/* ERROR codes: negative kernel errno values (kernel/include/core/syscall.h) */
#define NXW_EPERM              1           /* another client's window; clipboard: not the
                                              active window, or no recent input (1.3) */
#define NXW_EBADF              9           /* no such window */
#define NXW_ENOMEM             12          /* the server is out of mappings or memory */
#define NXW_EINVAL             22          /* bad size, flags, buffer, title or order */
#define NXW_EMFILE             24          /* too many windows */
#define NXW_ENOENT_PATH        2           /* SHELL_OPEN: no such item (1.1) */
#define NXW_ENOEXEC            8           /* SHELL_OPEN: no app opens it (1.1) */
#define NXW_EAGAIN             11          /* WINDOW_LIST: events are queued, ask again (1.2);
                                              CLIP_GET: the last CLIP_DATA is still unread (1.3) */

/* ============ Ops ============ */

/* Requests (client to server) */
#define NXW_OP_HELLO           0x0101u
#define NXW_OP_WIN_CREATE      0x0102u
#define NXW_OP_WIN_DESTROY     0x0103u
#define NXW_OP_WIN_SET_TITLE   0x0104u
#define NXW_OP_BUF_ATTACH      0x0105u
#define NXW_OP_COMMIT          0x0106u
#define NXW_OP_WIN_SET_CURSOR  0x0107u     /* 1.3 */
/* 0x0108-0x0109 are reserved for translucent content (buffers with alpha,
 * opaque region), deferred until after the beta; see Part B of
 * docs/desktop/proposals/display-security-and-protocol-1.1.md */
#define NXW_OP_CLIP_SET        0x010Au     /* 1.3 */
#define NXW_OP_CLIP_GET        0x010Bu     /* 1.3 */
#define NXW_OP_SHELL_OPEN      0x010Cu     /* 1.1 */
#define NXW_OP_WINDOW_LIST     0x010Du     /* 1.2, Task Manager only */
#define NXW_OP_WINDOW_CLOSE_OTHER 0x010Eu  /* 1.2, Task Manager only */

/* Events and replies (server to client) */
#define NXW_OP_WELCOME         0x0201u
#define NXW_OP_WIN_CREATED     0x0202u
#define NXW_OP_CONFIGURE       0x0203u
#define NXW_OP_FRAME_DONE      0x0204u
#define NXW_OP_CLOSE_REQUEST   0x0205u
#define NXW_OP_KEY             0x0206u
#define NXW_OP_POINTER         0x0207u
#define NXW_OP_CLIP_DATA       0x0208u     /* 1.3 */
#define NXW_OP_CLIP_CHANGED    0x0209u     /* 1.3 */
#define NXW_OP_OPEN_PATH       0x020Au     /* 1.1 */
#define NXW_OP_WINDOW_LIST_REPLY 0x020Bu   /* 1.2 */
#define NXW_OP_ERROR           0x02FFu

/* ============ Common parts ============ */

typedef struct {
    uint16_t op;            /* NXW_OP_* */
    uint16_t len;           /* whole message in bytes, header included */
    uint32_t seq;           /* client: request number; server: echoes it in
                               replies and errors, 0 in events */
} nxw_hdr_t;

typedef struct {
    int32_t  x, y;
    uint32_t w, h;
} nxw_rect_t;

/* ============ Requests ============ */

/* Must be the first message. Reply: WELCOME, or ERROR and the connection
 * is closed when the major version is not spoken. */
typedef struct {
    nxw_hdr_t hdr;
    uint16_t  major, minor;
    uint32_t  flags;        /* 0 */
} nxw_hello_t;

/* Content size in pixels (decorations are added outside it). x/y are the
 * window frame's top-left on screen, or NXW_POS_AUTO. The window is not
 * shown until its first COMMIT. Reply: WIN_CREATED with the size actually
 * granted (the server fits windows to the screen). */
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  width, height;
    int32_t   x, y;
    uint32_t  flags;        /* NXW_WIN_RESIZABLE */
    char      title[NXW_TITLE_MAX];
} nxw_win_create_t;

typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
} nxw_win_destroy_t;

typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    char      title[NXW_TITLE_MAX];
} nxw_win_set_title_t;

/* Carries exactly one shared-memory handle (READ and MAP rights needed;
 * the server maps it read-only and closes the handle). XRGB8888 pixels,
 * alpha ignored. The buffer replaces the current one at the next COMMIT. */
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  width, height;
    uint32_t  stride;       /* bytes per row: multiple of 4, >= width * 4 */
    uint64_t  offset;       /* first pixel's byte offset in the object */
} nxw_buf_attach_t;

/* count 0: the whole buffer changed; otherwise rects[0..count) in buffer
 * coordinates. Do not draw into the buffer again until FRAME_DONE. */
typedef struct {
    nxw_hdr_t  hdr;
    uint32_t   win;
    uint32_t   count;
    nxw_rect_t rects[NXW_DAMAGE_MAX];
} nxw_commit_t;

/* 1.1. Ask the shell to open path the way the user would from the desktop:
 * a folder in Files, a text file in Notes. path is absolute, NUL-terminated
 * inside the array, the rest zero. Only a client whose window has the focus
 * may ask (an app the user is working in), at most once per
 * NXW_SHELL_OPEN_INTERVAL_MS. No reply on success; ERROR with -NXW_EPERM
 * (not focused, or too soon), -NXW_EINVAL (bad path or flags), -NXW_ENOENT_PATH
 * (no such item) or -NXW_ENOEXEC (no app opens that kind of file). */
#define NXW_SHELL_OPEN_INTERVAL_MS 500u
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;          /* the asking window (must have the focus) */
    uint32_t  flags;        /* 0 */
    char      path[NXW_PATH_MAX];
} nxw_shell_open_t;

/* 1.2. List the windows on screen (Task Manager's Apps tab). Only the
 * Task Manager process the desktop started itself may ask; anyone else gets
 * ERROR -NXW_EPERM (logged). Reply: WINDOW_LIST_REPLY, or ERROR -NXW_EAGAIN
 * when events are queued for this client (ask again on the next refresh). */
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  flags;        /* 0 */
} nxw_window_list_t;

/* 1.2. Close another app's window. window and pid come from a
 * WINDOW_LIST_REPLY entry; the server refuses (-NXW_EBADF) when that window
 * is gone or now belongs to a different process, so a reused id never
 * closes the wrong app. Without NXW_CLOSE_FORCE the window's app gets
 * CLOSE_REQUEST, exactly as if the user clicked its close button (it may
 * ask to save first). With NXW_CLOSE_FORCE the server ends the app's
 * connection: every window of that app closes at once. Refused with
 * -NXW_EPERM: the caller is not Task Manager, the window is the desktop's
 * own (NXW_WL_SYSTEM) or the caller's. Every refusal and every forced
 * close is logged. No reply on success. Same caller rule as WINDOW_LIST. */
#define NXW_CLOSE_FORCE        0x1u
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  window;       /* entry.window */
    uint32_t  pid;          /* entry.pid: the process that must still own it */
    uint32_t  flags;        /* 0 or NXW_CLOSE_FORCE */
} nxw_window_close_other_t;

/* 1.3. The pointer's shape while it is over this window's content. The
 * server picks the shape everywhere else. No reply; ERROR -NXW_EINVAL for a
 * shape it does not know. */
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  shape;        /* NXW_CURSOR_* */
} nxw_win_set_cursor_t;

/* 1.3. Put text on the clipboard. Carries exactly one shared-memory handle
 * (READ and MAP rights) whose first `bytes` bytes are the text: 1 to
 * NXW_CLIP_MAX bytes of valid UTF-8 with no NUL. The server copies it and
 * closes the handle; the text outlives the app. Allowed only for the window
 * that has the keyboard focus, within NXW_CLIP_INPUT_MS of a KEY or BUTTON
 * event sent to it, and never while the screen is locked: otherwise ERROR
 * -NXW_EPERM. -NXW_EINVAL: bad size, flags or text. -NXW_ENOMEM: no memory.
 * A handle that is not shared memory, or an object smaller than `bytes`, is
 * a protocol violation. No reply on success. */
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  bytes;
    uint32_t  flags;        /* 0 */
    uint32_t  reserved;     /* 0 */
} nxw_clip_set_t;

/* 1.3. Ask for the clipboard's text; same rule as CLIP_SET. Reply:
 * CLIP_DATA, or ERROR (-NXW_EPERM, -NXW_ENOMEM, or -NXW_EAGAIN while an
 * earlier CLIP_DATA for this client could not be delivered yet). */
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
} nxw_clip_get_t;

/* ============ Events and replies ============ */

/* 1.3. Reply to CLIP_GET (seq echoed). bytes > 0: carries one new
 * shared-memory handle (READ and MAP, never WRITE) whose first `bytes` bytes are
 * valid UTF-8 with no NUL inside. bytes 0: the clipboard is empty, no
 * handle. */
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  bytes;
} nxw_clip_data_t;

/* 1.3. Sent to the active window when the clipboard changes and when the
 * window becomes active. Only the length, never the text. */
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  bytes;        /* 0: the clipboard is empty */
} nxw_clip_changed_t;

typedef struct {
    nxw_hdr_t hdr;
    uint16_t  major, minor;
    uint32_t  screen_w, screen_h;
    uint32_t  max_windows;  /* per client */
    uint32_t  max_size;     /* largest width or height */
} nxw_welcome_t;

typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  width, height;
} nxw_win_created_t;

typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  width, height;
    uint32_t  state;        /* NXW_STATE_* */
} nxw_configure_t;

typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  commit_seq;   /* hdr.seq of the COMMIT that was presented */
    uint64_t  time_ms;
} nxw_frame_done_t;

typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
} nxw_close_request_t;

typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint8_t   scancode;     /* PS/2 set 1 make code */
    uint8_t   ascii;        /* decoded character, 0 if none */
    uint8_t   pressed;      /* 1 down (or repeat), 0 up */
    uint8_t   modifiers;    /* NXW_MOD_* */
    uint32_t  time_ms;
} nxw_key_t;

typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  kind;         /* NXW_PTR_* */
    int32_t   x, y;         /* content-local pixels */
    uint32_t  buttons;      /* NXW_BUTTON_* held */
    int32_t   wheel;        /* WHEEL: notches, > 0 scrolls toward the end */
    uint32_t  time_ms;
} nxw_pointer_t;

/* 1.1. The shell asks a window to show path (Files: a folder the user
 * opened from the desktop while Files was already open). Same path rules
 * as SHELL_OPEN; the server checked it. */
typedef struct {
    nxw_hdr_t hdr;
    uint32_t  win;
    uint32_t  flags;        /* 0 */
    char      path[NXW_PATH_MAX];
} nxw_open_path_t;

/* 1.2. One window in WINDOW_LIST_REPLY. */
#define NXW_WL_MAX             NXW_WINDOWS_TOTAL
#define NXW_WL_TITLE_MAX       48          /* bytes of UTF-8 including the NUL; longer titles are cut */
#define NXW_WL_SYSTEM          0x1u        /* the desktop's own window: never closed by WINDOW_CLOSE_OTHER */
#define NXW_WL_SELF            0x2u        /* a window of the asking client */
#define NXW_WL_FOCUSED         0x4u
#define NXW_WL_MINIMIZED       0x8u
typedef struct {
    uint32_t  window;       /* the desktop's window id (not a protocol window id) */
    uint32_t  pid;          /* owning process; the desktop's own PID for NXW_WL_SYSTEM */
    uint32_t  flags;        /* NXW_WL_* */
    char      title[NXW_WL_TITLE_MAX];  /* valid UTF-8, NUL-terminated, rest zero */
} nxw_wl_entry_t;

/* 1.2. Reply to WINDOW_LIST: entries[0..count) in front-to-back order, the
 * rest zero. Fits one channel message (NX_CHAN_DATA_MAX, 1024 bytes). */
typedef struct {
    nxw_hdr_t      hdr;
    uint32_t       count;
    uint32_t       reserved;    /* 0 */
    nxw_wl_entry_t entries[NXW_WL_MAX];
} nxw_window_list_reply_t;

typedef struct {
    nxw_hdr_t hdr;
    uint16_t  op;           /* the request's op */
    uint16_t  reserved;     /* 0 */
    int32_t   code;         /* negative errno */
    uint32_t  win;          /* window concerned, 0 if none */
} nxw_error_t;

/* ============ Frozen layouts ============ */

_Static_assert(sizeof(nxw_hdr_t) == 8, "nxw_hdr_t is frozen at 8 bytes");
_Static_assert(sizeof(nxw_rect_t) == 16, "nxw_rect_t is frozen at 16 bytes");
_Static_assert(sizeof(nxw_hello_t) == 16, "nxw_hello_t is frozen at 16 bytes");
_Static_assert(sizeof(nxw_win_create_t) == 92, "nxw_win_create_t is frozen at 92 bytes");
_Static_assert(sizeof(nxw_win_destroy_t) == 12, "nxw_win_destroy_t is frozen at 12 bytes");
_Static_assert(sizeof(nxw_win_set_title_t) == 76, "nxw_win_set_title_t is frozen at 76 bytes");
_Static_assert(sizeof(nxw_buf_attach_t) == 32, "nxw_buf_attach_t is frozen at 32 bytes");
_Static_assert(sizeof(nxw_commit_t) == 272, "nxw_commit_t is frozen at 272 bytes");
_Static_assert(sizeof(nxw_welcome_t) == 28, "nxw_welcome_t is frozen at 28 bytes");
_Static_assert(sizeof(nxw_win_created_t) == 20, "nxw_win_created_t is frozen at 20 bytes");
_Static_assert(sizeof(nxw_configure_t) == 24, "nxw_configure_t is frozen at 24 bytes");
_Static_assert(sizeof(nxw_frame_done_t) == 24, "nxw_frame_done_t is frozen at 24 bytes");
_Static_assert(sizeof(nxw_close_request_t) == 12, "nxw_close_request_t is frozen at 12 bytes");
_Static_assert(sizeof(nxw_key_t) == 20, "nxw_key_t is frozen at 20 bytes");
_Static_assert(sizeof(nxw_pointer_t) == 36, "nxw_pointer_t is frozen at 36 bytes");
_Static_assert(sizeof(nxw_error_t) == 20, "nxw_error_t is frozen at 20 bytes");
_Static_assert(sizeof(nxw_shell_open_t) == 272, "nxw_shell_open_t is frozen at 272 bytes");
_Static_assert(sizeof(nxw_open_path_t) == 272, "nxw_open_path_t is frozen at 272 bytes");
_Static_assert(sizeof(nxw_window_list_t) == 12, "nxw_window_list_t is frozen at 12 bytes");
_Static_assert(sizeof(nxw_window_close_other_t) == 20, "nxw_window_close_other_t is frozen at 20 bytes");
_Static_assert(sizeof(nxw_wl_entry_t) == 60, "nxw_wl_entry_t is frozen at 60 bytes");
_Static_assert(sizeof(nxw_window_list_reply_t) == 976, "nxw_window_list_reply_t is frozen at 976 bytes");
_Static_assert(sizeof(nxw_win_set_cursor_t) == 16, "nxw_win_set_cursor_t is frozen at 16 bytes");
_Static_assert(sizeof(nxw_clip_set_t) == 24, "nxw_clip_set_t is frozen at 24 bytes");
_Static_assert(sizeof(nxw_clip_get_t) == 12, "nxw_clip_get_t is frozen at 12 bytes");
_Static_assert(sizeof(nxw_clip_data_t) == 16, "nxw_clip_data_t is frozen at 16 bytes");
_Static_assert(sizeof(nxw_clip_changed_t) == 16, "nxw_clip_changed_t is frozen at 16 bytes");
_Static_assert(sizeof(nxw_window_list_reply_t) <= 1024, "WINDOW_LIST_REPLY must fit one channel message");

#endif /* NEOLYX_NXWIN_PROTO_H */
