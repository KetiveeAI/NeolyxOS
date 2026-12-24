# Proposal: nxserver window server and protocol (week 3)

Status: **approved by the project owner on 2026-11-01 ("approve as
written").** Changing it needs the owner's sign-off again. Implemented so
far: step 1, `fb.flip_rects` (148, ABI 1.2); step 2, nxserver in the
desktop (`desktop/shell/nxserver`), the protocol header and
`tests/userland/wintest`; step 3, damage-driven frames
(`desktop/shell/nxserver/nxs_damage.c`, the frame loop in
`desktop/shell/desktop_shell.c`).
Plan: week 3 of the 1.0 Preview plan ("desktop becomes the nxserver
compositor, with damage tracking"). Builds on the approved kernel interface in
`kernel-shm-ipc.md` (ABI 1.1, merged in PRs #22 and #23).
Audited against `main` at 8a25c9a (2026-11-01).

## Why

Today only code compiled into the desktop can show a window. Every app
(Settings, Calculator, Notes, ...) is a render callback inside the desktop
process (`desktop_set_window_render`), so one bad app crashes the whole
shell. The kernel can now share memory and pass messages between processes.
Week 3 uses that to let a **separate process** open a window: it draws into a
shared-memory buffer, tells the window server which parts changed, and the
window server puts them on screen. Week 4 wraps the client side in
`libnxwindow` (C and REOX); week 5 moves the existing apps out of the desktop.

This document fixes three things that become public and hard to change later:

1. **Where the window server runs** (a process-architecture choice).
2. **The window protocol** that every app will speak, through `libnxwindow`.
3. **`fb.flip_rects` (syscall 148)**, a kernel ABI addition for presenting
   only the changed parts of the screen.

## What exists today (checked in the code)

| Piece | Today |
| --- | --- |
| Desktop process | `desktop/shell/desktop_shell.c`, PID 1, `PROC_FLAG_SYSTEM`. Owns `fb.map`, `fb.flip`, `input.poll`, `cursor.set` |
| Frame loop | `desktop_run()`: poll input, `render_desktop()`, sleep to a ~16 ms budget. Every frame redraws everything from the wallpaper up, then `fb.flip` copies the whole 1280x800 back buffer. In QEMU (TCG) a frame takes ~30 ms, ~14 ms of it rendering, even when nothing moves |
| Windows | `g_windows[MAX_WINDOWS]` (16) in the shell, z-order in `g_zorder`, server-drawn title bar, traffic lights, shadow and rounded corners (`draw_window_body`). Content comes from an in-process callback |
| Window manager | `window_manager.c`: tiling, snap, PiP, sidebar, spaces, minimize/restore animations, snapshots for Overview and Stage |
| Drawing | NXCanvas (`desktop/include/nxcanvas.h`), with `nxc_clip_rect` |
| `gui/nxrender_c` nxserver | `nxserver_compositor.c` is a sketch (region list, window list, `shm_key`); not built, not used. Named shm keys were rejected in the IPC spec in favour of handles |
| Kernel IPC | Handles, shm (141-143), channels (144-146), `obj.wait` (147), ports (150-152); `nx.*` port names only for system processes |

## Decision 1: the window server runs inside the desktop process

**Recommended:** nxserver is a module of the desktop process
(`desktop/shell/nxserver/`). The desktop registers port `nx.display`, accepts
client connections, and composites client windows in the same pass that draws
its own shell UI. A client window is an ordinary shell window (same
decorations, tiling, snap, minimize, Overview, Stage) whose content comes from
the client's buffer instead of a callback.

Why: the desktop already owns the framebuffer, input, cursor, z-order and all
window animations. Splitting them into a second process now would need a
second protocol for the shell itself (panels, global shortcuts, overlays) and
one more full-frame copy per frame, which doubles week 3. The protocol below
does not depend on this choice: clients cannot tell, so nxserver can become its
own process after 1.0 without changing any app.

**Alternative:** a separate `nxserver` process with the shell as a privileged
client. Better isolation (a shell crash would not close app windows) at the
cost described above. Not recommended for the Preview.

## Decision 2: server-side decorations, zero-copy buffers

- **Decorations are drawn by the server**, exactly as for today's windows, so
  every app looks native and a hung app can still be moved, minimized and
  closed. Clients draw only their content area.
- **Zero copy.** The server maps each client buffer read-only and composites
  straight from it. After a `COMMIT`, the client must not draw into that
  buffer again until the server sends `FRAME_DONE` for it (or it attaches a
  second buffer and alternates). A client that breaks this rule can only tear
  its own window: the server never trusts buffer contents, only reads pixels.

## Decision 3: present only what changed

- The server keeps a **damage region** per frame: client commit rectangles
  (moved to screen coordinates), old and new rectangles of windows that moved,
  resized, opened, closed or changed z-order, the cursor's old and new
  rectangles, and shell damage.
- **Shell damage is conservative.** Any shell activity (an input event the
  shell consumes, any running shell animation, any open overlay such as the
  app drawer, menus or Control Center, a clock change) damages the whole
  screen, as today. Components can later report smaller rectangles one by
  one; a component that does not is treated as "whole screen". Correctness
  first: when in doubt, redraw everything.
- **Amendment (owner, in chat 2026-12-23): quiet pointer moves.** A pointer
  move is not shell activity when it starts and ends in the content area of
  the same client window, no button changes, and nothing the shell draws can
  react to the pointer there. That means no overlay, menu, dialog, OSD,
  gesture, window animation or Stage; not the menu bar strip, the title bar
  (window controls) or a resize edge; not where the dock or taskbar could
  react (its edge band at full magnification plus 64 px, and a 4 px strip at
  every screen edge for autohide); no sidebar or picture-in-picture window;
  no window's controls under the pointer; no captured pointer (a button held
  in the content). The client draws its
  own hover from the pointer events it gets and commits that damage; the
  shell damages only the cursor's old and new rectangles (nothing with the
  hardware cursor). Any other move, including one that enters or leaves such
  a window, is shell activity as before. The frame log counts quiet moves.
- **Empty damage means no frame:** nothing is rendered and nothing is flipped.
  An idle desktop stops costing ~14 ms of rendering per frame.
- **Partial frames** render with the canvas clipped to the damaged rectangles
  (merged to at most 8; if they cover more than half the screen, the whole
  screen is redrawn) and present with `fb.flip_rects`.
- The loop waits with `obj.wait` on the port and every client channel, with
  a timeout of the time left to the next 16 ms frame tick, instead of
  `nx_sleep`. A client message wakes the server at once.

## Kernel: `fb.flip_rects` (148), needs sign-off

The IPC spec kept 148 reserved for this call "in week 5". Damage tracking needs
it now, so this proposal brings it forward.

| # | Name | Signature | Returns |
| --- | --- | --- | --- |
| 148 | `fb.flip_rects` | `int sys_fb_flip_rects(const void *src, const nx_fb_rect_t *rects, uint32_t count)` | 0 |

```c
/* kernel/include/core/nx_fb.h (new, public) */
typedef struct {
    int32_t  x, y;          /* top-left, screen pixels */
    uint32_t w, h;
} nx_fb_rect_t;             /* 16 bytes, frozen */

#define NX_FB_RECTS_MAX     64
#define NX_ABI_FLAG_FB_RECTS 0x0004u   /* in nx_abi_info_t.flags */
```

- `src` is the caller's full linear back buffer (`width * 4` bytes per row,
  `height` rows), the same layout `fb.flip` takes, validated the same way.
- Each rectangle is clipped to the screen (64-bit arithmetic, no overflow);
  empty results are skipped. Only the clipped rectangles are copied, row by
  row, converting to the hardware pitch.
- Unlike `fb.flip`, it never draws the kernel's fallback cursor. The desktop
  already hides it and draws its own cursor into the frame.
- **Only `PROC_FLAG_SYSTEM` processes may call it** (`-EPERM`, logged). It is
  new, so this breaks nothing.
- Errors: `-EINVAL` (count 0 or above 64), `-EFAULT` (bad `src` or `rects`),
  `-EPERM`, `-ENODEV` (no framebuffer).
- ABI: `NX_ABI_MINOR` 1 to 2; `abi.query` sets `NX_ABI_FLAG_FB_RECTS`.

Not in this proposal: restricting the **existing** `fb.map`, `fb.flip`,
`cursor.set` and `input.poll` to system processes. That is still the open
week 1 question; it becomes safe to enforce in week 5, once apps have
`libnxwindow` instead of drawing to the framebuffer (this also replaces the
REOX NxUI direct-framebuffer path).

## The window protocol (version 1.0)

### Transport

- A client calls `port.connect("nx.display")` and gets a channel. One channel
  per client process; the server learns the client PID from `port.accept`.
- Every message is one channel message: a fixed little-endian struct of at
  most 1024 bytes that starts with a header. Only `BUF_ATTACH` carries a
  handle (exactly one shm handle). The protocol never carries channel or port
  handles, so the endpoint-cycle limitation noted in PR #23 cannot be reached
  through it.
- The public header is `sdk/nxwindow/nxwin_proto.h` (C, `_Static_assert` on
  every size). `libnxwindow` (week 4) is the supported way to speak it.

```c
typedef struct {
    uint16_t op;            /* NXW_OP_* */
    uint16_t len;           /* whole message in bytes, header included */
    uint32_t seq;           /* client: request number; server: echoes it in
                               replies and errors, 0 in events */
} nxw_hdr_t;                /* 8 bytes */

typedef struct { int32_t x, y; uint32_t w, h; } nxw_rect_t;   /* 16 bytes */

#define NXW_PROTO_MAJOR  1
#define NXW_PROTO_MINOR  0
#define NXW_TITLE_MAX    64        /* bytes of UTF-8 including the NUL */
#define NXW_DAMAGE_MAX   16        /* rectangles per COMMIT */
```

### Requests (client to server)

| Op | Name | Body (after the header) | Reply |
| --- | --- | --- | --- |
| 0x0101 | `HELLO` | `u16 major, u16 minor, u32 flags (0)` | `WELCOME` |
| 0x0102 | `WIN_CREATE` | `u32 width, u32 height, i32 x, i32 y, u32 flags, char title[64]` | `WIN_CREATED` |
| 0x0103 | `WIN_DESTROY` | `u32 win` | none |
| 0x0104 | `WIN_SET_TITLE` | `u32 win, char title[64]` | none |
| 0x0105 | `BUF_ATTACH` | `u32 win, u32 width, u32 height, u32 stride, u64 offset` + 1 shm handle | none |
| 0x0106 | `COMMIT` | `u32 win, u32 count, nxw_rect_t rects[16]` | `FRAME_DONE` later |

- `HELLO` must be the first message. A major version the server does not
  speak is refused with `ERROR` and the channel is closed.
- `WIN_CREATE`: content size in pixels (decorations are added outside it).
  `x`/`y` = `NXW_POS_AUTO` (`INT32_MIN`) lets the server place it (cascade,
  inside the work area). `flags`: `NXW_WIN_RESIZABLE` (0x1); other bits must be
  0. The title must be NUL-terminated valid UTF-8; invalid bytes are replaced
  when drawn. The window is not shown until its first `COMMIT`.
- `BUF_ATTACH`: format is XRGB8888 (alpha ignored; windows are opaque, the
  server masks the rounded corners). The server maps the shm read-only, checks
  `stride` (multiple of 4, at least `width * 4`, at most 16384) and that
  `offset + stride * height` fits in the object (64-bit math), then closes the
  handle; its mapping keeps the memory alive. The new buffer replaces the old
  one at the next `COMMIT`, and the old mapping is removed then.
- `COMMIT`: `count` 0 means the whole buffer changed; otherwise up to 16
  rectangles in buffer coordinates, clipped to the buffer. The server copies
  nothing; it composites from the buffer and replies `FRAME_DONE` once that
  commit has been presented.

### Events and replies (server to client)

| Op | Name | Body |
| --- | --- | --- |
| 0x0201 | `WELCOME` | `u16 major, u16 minor, u32 screen_w, u32 screen_h, u32 max_windows, u32 max_size` |
| 0x0202 | `WIN_CREATED` | `u32 win, u32 width, u32 height` |
| 0x0203 | `CONFIGURE` | `u32 win, u32 width, u32 height, u32 state` (`MAXIMIZED` 0x1, `TILED` 0x2, `ACTIVE` 0x4) |
| 0x0204 | `FRAME_DONE` | `u32 win, u32 commit_seq, u64 time_ms` |
| 0x0205 | `CLOSE_REQUEST` | `u32 win` |
| 0x0206 | `KEY` | `u32 win, u8 scancode, u8 ascii, u8 pressed, u8 modifiers, u32 time_ms` |
| 0x0207 | `POINTER` | `u32 win, u32 kind, i32 x, i32 y, u32 buttons, i32 wheel, u32 time_ms` |
| 0x02FF | `ERROR` | `u16 op, u16 reserved, i32 code (negative errno), u32 win` |

- `CONFIGURE` is sent when the user resizes, maximizes, tiles or restores the
  window, or when it gains or loses focus. The client should attach and commit
  a buffer of the new size; until it does, the server shows the old buffer
  anchored top-left on the window background.
- `CLOSE_REQUEST`: the user clicked the close button. The client decides
  (save prompts, etc.) and sends `WIN_DESTROY`. The server never closes a
  client window on its own while the client is alive, except on a protocol
  error.
- `POINTER` `kind`: `MOTION` 1, `BUTTON` 2, `ENTER` 3, `LEAVE` 4, `WHEEL` 5.
  Coordinates are content-local. Keys go to the focused window, pointer events
  to the window under the cursor. Shell shortcuts (NX key, NX+Tab, drawer,
  Control Center) are handled by the shell first and never reach clients.

### Errors and limits

- **Recoverable** mistakes get an `ERROR` and the connection stays open:
  unknown or foreign window id (`-EPERM` for another client's window, `-EBADF`
  for none), size out of range (`-EINVAL`), too many windows (`-EMFILE`), a
  buffer too small for its stride and height (`-EINVAL`), `COMMIT` before any
  buffer (`-EINVAL`).
- **Protocol violations close the connection** and are logged with the PID:
  `len` that does not match the op, an unknown op, anything before `HELLO`, a
  wrong handle count, a handle that is not shared memory, a message larger
  than its struct. All of that client's windows go away.
- A client that exits or crashes: its channel reports `PEER_CLOSED`, and the
  server destroys its windows and unmaps its buffers in the same frame.
- Limits: 8 windows per client; 16 windows in total (the shell's
  `MAX_WINDOWS`, shared with in-process apps until week 5); 16 clients; width
  and height 1 to 4096 (a 4096x4096 buffer is the 64 MiB shm maximum).
- **The server never blocks on a client.** Sends that fail with `-EAGAIN` go
  to a per-client queue of 64 messages; pointer motion and `FRAME_DONE` are
  coalesced; on overflow the oldest motion events are dropped first, and every
  drop is counted and logged at most once per second per client.

### Logging and audit

Logged to serial: every connect and disconnect (PID), every window create and
destroy (PID, window id, size), every protocol violation (PID, op, reason),
every dropped-event burst. Commits and frames are not logged in normal builds
(hundreds per second); an `NXSERVER_TRACE` build flag logs them.

## Protocol 1.1: shell open (implemented 2026-11-10)

Added so the built-in apps can leave the desktop process (stream S2) and
still hand work to each other, starting with Files (Path) opening a text file
in Notes. Approved by the project owner on 2026-11-10. No kernel change.

### Negotiation

- `NXW_PROTO_MINOR` is 1. `HELLO` carries the client's minor; `WELCOME`
  answers with `min(client minor, server minor)`, the **negotiated minor**.
  libnxwindow also caps a server's answer at its own minor.
- A 1.1 request on a connection that negotiated 1.0 is a protocol violation
  (`NXW_V_OP`, the same as an unknown op), and the connection is closed.
- The server sends 1.1 events only to clients that negotiated 1.1, so a 1.0
  client never receives an op it does not know. Every 1.0 struct, number and
  rule is unchanged.
- Ops 0x0107 to 0x010B and 0x0208 to 0x0209 stay reserved for the display
  security batch (cursor shapes, clipboard, translucent content), which
  becomes protocol 1.2 (`docs/desktop/proposals/display-security-and-protocol-1.1.md`, Part B).

```c
#define NXW_PATH_MAX               256   /* bytes including the NUL */
#define NXW_SHELL_OPEN_INTERVAL_MS 500   /* per client */
#define NXW_ENOENT_PATH            2     /* ERROR code -2: nothing at the path */
#define NXW_ENOEXEC                8     /* ERROR code -8: no app opens it */
```

| Op | Name | Direction | Body (after the header) | Size |
| --- | --- | --- | --- | --- |
| 0x010C | `SHELL_OPEN` | client to server | `u32 win, u32 flags (0), char path[256]` | 272 |
| 0x020A | `OPEN_PATH` | server to client | `u32 win, u32 flags (0), char path[256]` | 272 |

### `SHELL_OPEN`: an app asks the desktop to open a path

The desktop decides what opens it: a folder opens in Path, a `.txt` or `.md`
file in Notes. An app can never start an arbitrary program this way. The
server checks, in this order, and answers a failure with `ERROR` (the
connection stays open):

1. `win` is one of the client's own windows (`-EBADF` or `-EPERM`, as for
   every 1.0 request).
2. `flags` is 0 and the path passes `nxw_path_check`
   (`desktop/shell/nxserver/nxw_check.c`): NUL inside the field, not empty,
   absolute, valid UTF-8, no control characters, DEL or backslash, no empty,
   `.` or `..` component. A trailing `/` is allowed. Otherwise `-EINVAL`.
3. That window has the focus, so a background app cannot open things on its
   own (`-EPERM`).
4. At most one request per 500 ms per client (`-EPERM`).
5. The shell normalizes the path again and looks it up
   (`desktop_shell_open_path`, `desktop/shell/files_launcher.c`): nothing
   there is `-2` (`NXW_ENOENT_PATH`), a file no app opens is `-8`
   (`NXW_ENOEXEC`).

Every accepted request is logged with the PID and the path, and every refusal
with the PID and the reason.

### `OPEN_PATH`: the desktop asks an app to show a path

Sent when the user opens a folder (desktop icon, Notes "Show in Path") while
Path is already running. The desktop sends it only to a window whose process
it started itself from `/apps/Path` (it keeps the last 8 PIDs it started per
app), never because of the window title, which any client can set. The path
has passed `nxw_path_check`. Because the message is larger than an event
queue slot, the server sends it only when nothing is queued ahead of it for
that client; otherwise the desktop opens a new Path window at the folder
instead. libnxwindow drops an `OPEN_PATH` that is empty, relative,
unterminated or has flags set, and gives the app `NXW_EV_OPEN_PATH`.

### Library and tests

- libnxwindow: `nxw_shell_open(w, path)` (returns `-EPROTO` on a 1.0
  server, `-EINVAL` for a missing, relative or over-long path) and the
  `NXW_EV_OPEN_PATH` event.
- `tests/host/nxw_check_test.c`: sizes, per-op minor, and every path rule.
- `tests/host/nxwindow_test.c` (`test_proto_1_1`): negotiation with 1.0, 1.1
  and newer servers, refused calls send nothing, `OPEN_PATH` dropped from a
  1.0 server and when malformed.
- QEMU (2026-11-10): Path opens a `.txt` in Notes through `SHELL_OPEN`, and
  Notes' folder button shows the folder in the running Path through
  `OPEN_PATH`.

## Protocol 1.2: window list for Task Manager (implemented 2026-12-07)

Task Manager left the desktop process (stream S2, PR #92), so it can no
longer read the desktop's window table to show open apps and close them.
Protocol 1.2 gives it exactly two requests for that. Approved by the project
owner on 2026-12-07 with these limits: only a Task Manager process the
desktop started itself may use them, the desktop's own windows are refused,
and every refusal and every forced close is logged. Any further request, or
a looser caller check, needs the owner's approval first. No kernel change.

### Negotiation

- `NXW_PROTO_MINOR` is 2; negotiation is unchanged (`min(client, server)`).
- A 1.2 request on a connection that negotiated 1.0 or 1.1 is a protocol
  violation (`NXW_V_OP`) and the connection is closed. A 1.1 client never
  receives `WINDOW_LIST_REPLY`, because it is only ever a reply to a 1.2
  request. libnxwindow refuses the 1.2 calls with `-EPROTO`, sending nothing,
  when the server negotiated less than 1.2.
- Every 1.0 and 1.1 struct, number and rule is unchanged. Ops 0x0107 to
  0x010B and 0x0208 to 0x0209 stay reserved for the display security batch,
  which becomes protocol 1.3 (`display-security-and-protocol-1.1.md`).

```c
#define NXW_EAGAIN         11          /* WINDOW_LIST: events queued, ask again */
#define NXW_CLOSE_FORCE    0x1u        /* WINDOW_CLOSE_OTHER flag */
#define NXW_WL_MAX         16          /* entries per reply (NXW_WINDOWS_TOTAL) */
#define NXW_WL_TITLE_MAX   48          /* bytes of UTF-8 including the NUL */
#define NXW_WL_SYSTEM      0x1u        /* the desktop's own window */
#define NXW_WL_SELF        0x2u        /* a window of the asking client */
#define NXW_WL_FOCUSED     0x4u
#define NXW_WL_MINIMIZED   0x8u
```

| Op | Name | Direction | Body (after the header) | Size |
| --- | --- | --- | --- | --- |
| 0x010D | `WINDOW_LIST` | client to server | `u32 flags (0)` | 12 |
| 0x010E | `WINDOW_CLOSE_OTHER` | client to server | `u32 window, u32 pid, u32 flags` | 20 |
| 0x020B | `WINDOW_LIST_REPLY` | server to client | `u32 count, u32 reserved (0), entry[16]`; entry = `u32 window, u32 pid, u32 flags, char title[48]` | 976 |

### Who may ask

The caller must be the process the desktop spawned for the built-in app
"Task Manager" (`/apps/TaskManager`), checked with
`desktop_app_started_pid("Task Manager", pid)`: the same PID trust that
`OPEN_PATH` uses (the PID the shell started, still holding its
connection). A window title is never trusted. Any other client gets
`ERROR -EPERM`, logged with its PID and the reason, and keeps its
connection.

### `WINDOW_LIST`

Lists the visible windows, front to back. `window` is the desktop's window
id (the same for client windows and the desktop's own), `pid` the owning
process. The desktop's own windows (Settings, Shell and other views drawn by
the desktop) are listed with `NXW_WL_SYSTEM` and the desktop's PID, so Task
Manager can show them, but they can never be closed through 1.2. Titles are
sanitized (invalid UTF-8 and control characters become `?`) and cut at a
character boundary to fit 48 bytes. The reply is larger than an event-queue
slot, so, as with `OPEN_PATH`, it is sent only when nothing is queued ahead
of it; otherwise the answer is `ERROR -EAGAIN` and Task Manager asks again
at its next refresh (once a second). A request with `flags` set is
`-EINVAL`.

### `WINDOW_CLOSE_OTHER`

`window` and `pid` come from a list entry. The server checks, in this order
(`nxw_close_other_check`, `desktop/shell/nxserver/nxw_check.c`), and answers
a failure with `ERROR` (the connection stays open):

1. The caller is Task Manager (`-EPERM`).
2. `flags` is 0 or `NXW_CLOSE_FORCE` (`-EINVAL`).
3. The window exists (`-EBADF`).
4. It is not the desktop's own window (`-EPERM`).
5. It still belongs to `pid`, so a reused window id never closes another
   app (`-EBADF`).
6. It is not the caller's own window (`-EPERM`). PID 1 has no special rule
   (2026-12-24): the desktop's own windows are refused by check 4.
7. It is not already closing (`-EBADF`).

Then, without `NXW_CLOSE_FORCE`, the owning app gets `CLOSE_REQUEST`, exactly
as when the user clicks its close button: it may save first or keep the
window open. With `NXW_CLOSE_FORCE`, the server ends the owning app's
connection: every window of that app closes at once, as for a client that
broke the protocol, and the app sees its connection closed (a view-host app
then exits). The process itself is not killed; the kernel has no call for
that yet. Every request is logged with both PIDs and the window, every
refusal with the reason, and every forced close on its own line starting
`FORCED CLOSE`.

### Task Manager

The Apps tab lists the windows (System ones marked and not closable). End
Task asks for a close; if the window is still there after 3 seconds the
button becomes Force Quit, behind a confirmation. A refusal from the server
is shown in the status line.

### Library and tests

- libnxwindow: `nxw_window_list(out, cap, &count)` (synchronous, 2 s;
  `-EAGAIN` is not logged) and `nxw_window_close_other(window, pid, flags)`
  (asynchronous; a refusal arrives as `NXW_EV_ERROR`).
- `tests/host/nxw_check_test.c`: sizes, per-op minor, framing, every caller
  and close rule, title cutting.
- `tests/host/nxwindow_test.c` (`test_proto_1_2`): a 1.1 server (calls
  refused, nothing sent), reply matching with events queued meanwhile, cap,
  refusal, busy server, bad count, unterminated title, timeout, close and
  force close sent, refusal event, a stray reply dropped.

## Protocol 1.3: cursor shapes and the text clipboard (implemented 2026-12-22)

`WIN_SET_CURSOR` (0x0107), `CLIP_SET` (0x010A), `CLIP_GET` (0x010B),
`CLIP_DATA` (0x0208) and `CLIP_CHANGED` (0x0209). The spec, the rules and what
was built are in `display-security-and-protocol-1.1.md` (B1, B2 and "B1 and B2
as implemented"). `NXW_PROTO_MINOR` is 3; a 1.3 request on an older connection
is a violation, and older clients never get the two new events. 0x0108 and
0x0109 stay reserved for translucent content.

## Work plan (one PR each, tested in QEMU, merged before the next)

1. **Kernel:** `fb.flip_rects` (148), `nx_fb.h`, ABI 1.2, and a userland test
   (rejected for non-system processes, rectangle clipping, bad pointers).
2. **nxserver in the desktop:** port `nx.display`, the protocol, client
   windows as shell windows, input routing, cleanup on disconnect.
   `tests/userland/wintest` speaks the raw protocol: opens a window, animates
   a square with small damage rectangles, answers `CONFIGURE` and
   `CLOSE_REQUEST`; a `hostile` mode sends every malformed case above.
3. **Damage-driven frames:** damage region, idle frames skipped, clipped
   partial rendering, `fb.flip_rects`, `obj.wait`-paced loop. The frame log
   shows skipped frames and per-frame damaged area.

### Week 3 exit test

- `wintest` opens a window from a separate process; it can be dragged, tiled,
  minimized, restored and closed like a built-in window, and keys and clicks
  reach it.
- An idle desktop renders no frames (the log shows them skipped); a client
  animating a 64x64 square costs about that square, not the whole screen.
- Killing or crashing `wintest` removes its window and returns all its memory.
- Every hostile case leaves the desktop running and is logged.
- shmtest, ipc_test and fdtest still pass.

## Not in this proposal

- `libnxwindow` (week 4), moving existing apps out of process (week 5).
- Transparent windows, other pixel formats, HiDPI scaling, per-client cursor
  shapes, clipboard, drag and drop, popup/menu surfaces. Each is a later
  protocol minor version (1.1 added only shell open, above); unknown ops are refused, so old servers fail
  cleanly.
- Restricting `fb.map`/`fb.flip`/`cursor.set`/`input.poll` (week 5, see above).

## Alternatives considered

- **Separate nxserver process** (Decision 1): more isolation, roughly double
  the week 3 work and one more full-frame copy. Possible after 1.0 without
  changing clients.
- **Client-side decorations:** apps would draw their own title bars; a hung
  app could not be moved or closed, and looks would drift between apps.
- **Copy on commit** (server copies damaged pixels into its own surface):
  protects against a client drawing after `COMMIT`, but costs a server-side
  copy of every window (up to 4 MiB each) and an extra copy per frame. Zero
  copy only lets a misbehaving client tear its own window.
- **Keeping full redraws and only adding the protocol:** simpler, but every
  client frame would cost a full-screen render (~14 ms in QEMU) and the idle
  desktop would keep burning CPU, which the Preview cannot afford on real
  hardware.
