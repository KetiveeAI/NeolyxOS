# NeolyxOS REOX SDK

REOX is the platform language of NeolyxOS, the way Swift is the platform
language of macOS.  This directory is how a NeolyxOS application consumes it.
REOX itself (compiler, runtime, standard library) lives in its own repository
and is **not vendored here**; `toolchain.env` records where it is.

```
sdk/
  README.md              this file
  REOXC_REQUIREMENTS.md  what reoxc must grow for NeolyxOS (for the REOX team)
  toolchain.env          REOX_ROOT, reoxc host/system paths (shell + make)
  reox.mk                GNU make include: %.c: %.rx rule, flags, support objects
  tools/reoxc-neolyx     front-end wrapper until reoxc has --target neolyx
  crt/rx_crt0_neolyx.c   _start for REOX apps (calls int main(void))
  crt/rx_mem_neolyx.c    memset/memcpy/memmove/strdup/... for freestanding apps
  nxui/nxui.h, nxui.c    NxUI: the REOX-visible UI API over gui/nxrender_c
  modules/nxui.rx        the `nxui` REOX module: `import nxui;` (Window, Stack, Grid, Label, Button)
  nxwindow/nxwin_proto.h window protocol 1.0 (wire format, nxserver <-> apps)
  nxwindow/nxwindow.h    libnxwindow: open windows, draw, read events (C)
  package.mk             GNU make include: app-check, app-package, app-info
  nxpkg/                 .nxpkg package format and manifest checker (freestanding C)
  tools/nxpkg/           host tool: check, pack, verify, info, list, unpack
```

## Packaging an app

An app that includes `sdk/package.mk` gets three targets:

```
make app-check      # manifest.npa valid, program and icon present
make app-package    # build/Name.nxpkg, verified after writing
make app-info       # manifest fields and file list of the package
```

`.nxpkg` is one file that carries the bundle (`Name.app`); it installs to
`/Applications/Name.app`. Format and manifest rules:
`System/Library/Specs/nxpkg.md`. The reader in `nxpkg/` is freestanding C, so
NeolyxOS can use the same code. Installing on NeolyxOS itself is not done yet.

## The pipeline

```
app.rx --reoxc--> app.c --gcc (freestanding)--> app.o --ld user.ld--> bin/app
                   ^                                   |
         rx_core.h (REOX repo)             libnxrender_neolyx.a  (gui/nxrender_c)
                                           librx_neolyx.a         (REOX repo, runtime/)
                                           crt0 + mem shims + NxUI + libnxwindow (this sdk)
                                           libc_stubs.c + nx_malloc.c (desktop/lib)
```

1. `reoxc compile --emit c --target neolyx -o out.c in.rx` turns REOX into
   freestanding C11 whose only includes are `<stdint.h>`, `<stdbool.h>`,
   `<stddef.h>` and `rx_core.h`.  The SDK reaches reoxc through
   `tools/reoxc-neolyx`, which finds it (toolchain.env), checks its version,
   and calls it with that command line.  A reoxc without `--target` (1.1.x
   before the NeolyxOS target) is driven with the legacy `reoxc in.rx -o
   out.c` spelling instead.  The wrapper never edits the generated C.
2. The C is compiled with the same flags as every NeolyxOS userspace binary
   (`desktop/Makefile`): `-ffreestanding -fno-stack-protector -mno-red-zone`,
   no libc, and linked with `ld -nostdlib -T desktop/user.ld`.
3. The link pulls in `gui/nxrender_c/libnxrender_neolyx.a` (nxrender built
   freestanding, `make -C gui/nxrender_c neolyx`) and `librx_neolyx.a` from
   the REOX repository (`make reox-runtime`, below).

## Using the SDK in an app

`desktop/apps/Calculator.app` is the reference.  Minimal Makefile:

```make
include ../../../sdk/reox.mk          # from desktop/apps/<Name>.app/

REOX_SRCS  := src/main.rx
REOX_GEN_C := $(REOX_SRCS:.rx=.c)
APP_OBJS   := $(REOX_GEN_C:.c=.o)
.PRECIOUS: $(REOX_GEN_C)

all: bin/app
bin/app: $(APP_OBJS) $(REOX_SUPPORT_OBJS) $(REOX_LDLIBS)
	@mkdir -p bin
	$(LD) $(NEOLYX_USER_LDFLAGS) -o $@ $(APP_OBJS) $(REOX_SUPPORT_OBJS) $(REOX_LDLIBS)
%.o: %.c
	$(CC) $(REOX_CFLAGS) -c $< -o $@
```

`reox.mk` provides:

| Variable | Meaning |
|---|---|
| `REOXC` | compiler front end (default: `tools/reoxc-neolyx`) |
| `REOX_CFLAGS` | freestanding flags + nxrender, NxUI, libnxwindow, desktop, kernel core and REOX runtime include paths |
| `REOX_LDLIBS` | `librx_neolyx.a` + `libnxrender_neolyx.a` |
| `REOX_SUPPORT_OBJS` | crt0, memory shims, NxUI, libnxwindow, `libc_stubs.o`, `nx_malloc.o`, built under `build/` |
| `REOX_RUNTIME_LIB` | expected path of `librx_neolyx.a`; override on the command line |
| `REOX_RUNTIME_AVAILABLE` | `1` when that archive exists, else `0` |
| `NEOLYX_USER_LDFLAGS` | `-nostdlib -T desktop/user.ld` |

`make reox-info` prints the resolved paths; `make reox-runtime` builds
`librx_neolyx.a` in the REOX checkout (`make -C $REOX_ROOT/reox-lang/runtime
neolyx NEOLYX_ROOT=<this tree>`).

### When `librx_neolyx.a` is missing

Every REOX program needs the runtime: `string` values are reference-counted
`rx_string`s, layers and structs with reference fields use ARC, and
`print`, interpolation, arrays and the math builtins live there.  The SDK
never builds it implicitly (the REOX checkout is read-only to NeolyxOS);
the link stops with

```
reox.mk: missing <path>/librx_neolyx.a
reox.mk: build it with 'make reox-runtime' (runs: make -C ... neolyx NEOLYX_ROOT=...)
```

In the REOX repo, `make -C reox-lang/runtime symcheck` verifies that the
archive needs nothing outside the link contract of
`REOXC_REQUIREMENTS.md` section 2.

Point the SDK at an archive built elsewhere with
`make REOX_RUNTIME_LIB=/path/to/librx_neolyx.a`.

## Writing the app

### Entry point and hooks

* `fn main() -> int` (and `fn main()`, which returns 0) becomes
  `int main(void)`; `crt/rx_crt0_neolyx.c` provides `_start`, calls it and
  exits with its status.
* `pub fn rx_ui_on_action(act: int)` is called when a button whose action
  id was set with `nxui_button_set_action` is clicked.
* `pub fn rx_ui_on_key(key: int)` receives ASCII key presses.

Both hooks are weak symbols: an app that does not export them gets one
logged diagnostic instead of a crash.

### The `nxui` module (`modules/nxui.rx`)

A REOX application imports the module instead of declaring NxUI's C
functions itself.  `tools/reoxc-neolyx` puts `sdk/modules` on the import path
(`REOX_IMPORT_PATH`; it needs a reoxc with `-I` support), so the application
keeps no copy of it:

```reox
import nxui;

ref struct Counter { n: int }

fn main() -> int {
    let win = Window.create("Counter", 240, 160);
    let root = Stack.vertical(8);
    let shown = Label.create("0");
    let plus = Button.create("+");
    let mut state = Counter { n: 0 };
    plus.on_click(action() {
        state.n = state.n + 1;
        shown.set_text(str(state.n));
    });
    root.add_label(shown);
    root.add_button(plus);
    win.set_content(root);
    return win.run();
}
```

An action given to `on_click` or `on_key` may use variables from around it.
Only a function that captures nothing can be given to C, so the module gives
NxUI one of its own functions and a token (`nxui_button_on_click`,
`nxui_window_on_key`) and keeps the application's actions in a table; they
stay there until the application exits.  Every call returns `false` (or an
invalid widget, see `is_valid()`) when NxUI refused it.  A complete example
with a host test is `tests/userland/nxuirx`.

The module is not kept next to `nxui.c`: the `%.c: %.rx` rule would write
over `nxui.c`.

#### Views: describing the window instead of building it

The module can also keep the widgets in step with a description.  State
lives in a `layer`; `body()` returns a `View`; `ui_mount` shows it:

```reox
import nxui;

layer Counter {
    @Bind let n: int = 0;

    fn body() -> View {
        return ui_vstack(8, [
            ui_label(str(self.n)).font_size(32),
            ui_button("+", action() { self.n = self.n + 1; })
        ]);
    }
}

fn main() -> int {
    let win = Window.create("Counter", 240, 160);
    let counter = Counter {};
    ui_mount(win, action() -> View { return counter.body(); });
    return win.run();
}
```

- Views are made with `ui_label`, `ui_button`, `ui_vstack`, `ui_hstack` and
  `ui_grid`, and adjusted with `font_size`, `color`, `colors`, `background`,
  `aligned`, `cell_size` and `keyed`.
- After an event handler has written a `@Bind` field, `body()` runs again
  (once per turn, in NxUI's update handler).  The new description is
  compared with the one on screen place by place: a view of the same kind
  and key keeps its widget and only what differs is set; anything else is
  removed, freed and made again.  A stack with a different gap, a grid with
  different columns and a button with a different label need a new widget.
- `body()` must only describe.  A `@Bind` write while it runs is logged as a
  failure.
- `ui_size_class()` is `UI_COMPACT` (under 600 pixels wide), `UI_REGULAR` or
  `UI_WIDE` (from 1024).  When the window's class changes the view is built
  again, so `body()` can return a different layout for each.
- One window per application can be mounted.  `ui_view_failures()` counts
  NxUI calls that failed while the widgets were brought in step.

Needs a reoxc that counts `@Bind` writes inside actions (KetiveeAI/Reox#17,
merged).
Example with a host test: `tests/userland/nxuiview`.

#### Panels: the whole app as one declaration

A REOX `panel` is a layer that also names its window.  The compiler gives it
`run()`, which calls this module's `ui_run_panel`: it opens a resizable
window of that title and size, mounts `root()` and handles events until the
window closes.

```reox
import nxui;

panel Main {
    title: "Counter",
    size: (240, 160),

    @Bind let n: int = 0;

    fn root() -> View {
        return ui_vstack(8, [
            ui_label(str(self.n)).font_size(32),
            ui_button("+", action() { self.n = self.n + 1; })
        ]);
    }
}

fn main() -> int {
    return Main.run();
}
```

`run()` returns the number of errors NxUI and the view code saw (0 is a
clean run), or -1 when the window could not be opened.  One panel per
application can run.  Needs a reoxc with panels (KetiveeAI/Reox#21, merged).
Example with a host test: `tests/userland/nxuipanel`.

#### Pointer events: mouse, touch and pen in one shape

`.on_pointer(handler)` on any view reports presses on it:

```reox
ui_label(self.text()).on_pointer(action(e: PointerEvent) {
    if e.is_down() || e.is_move() {
        self.x = e.x;
        self.y = e.y;
    }
})
```

- A `PointerEvent` has `kind` (`is_down()`, `is_move()`, `is_up()`,
  `is_cancel()`), `x` and `y` in pixels from the view's top left corner,
  `pointer_id` (tells fingers apart; 0 for the mouse) and `source`
  (`is_mouse()`, `is_touch()`, `is_pen()`).
- A press goes to the innermost view under the pointer that has a handler.
  That view then gets every move and the release, also outside its bounds:
  a drag does not end when the pointer leaves the view.
- A press ends with up, or with cancel when the view is taken off the
  screen while pressed.  Moves without a press are not reported.
- Handlers only observe: a button under the pointer still gets its click.
- The handler runs during event dispatch; change `@Bind` state in it and
  the view is built again afterwards.

In C this is `nxui_widget_on_pointer(widget, handler, token)` (see
`nxui.h`).  NeolyxOS delivers the mouse today; the renderer bridge takes
touch and pen through the same call (`reox_window_pointer_event`) once the
window server reports them.  Host test: `tests/userland/nxuipointer`.

### NxUI (`nxui/nxui.h`)

`extern fn` parameters can be `int`, `float`, `bool` and `string` (passed
to C as `const char*`; a returned `const char*` is copied into an
`rx_string`), but not function types yet, so NxUI uses validated 64-bit integer handles (0 is never
valid; stale or wrong-kind handles are rejected and logged).  Declare what
you use:

```reox
extern fn nxui_window_create(title: string, width: int, height: int) -> int;
extern fn nxui_grid(cols: int, gap: int) -> int;
extern fn nxui_button_create(label: string) -> int;
extern fn nxui_button_set_action(button: int, act: int) -> int;
extern fn nxui_run(window: int) -> int;
```

`nxui_run` connects to the desktop's window server through libnxwindow
(`nxwindow/nxwindow.h`), opens the NxUI window as a real window with the
server's title bar and close button, and runs it until `nxui_quit()` or the
close button; it then closes the connection.  The window is the size given to
`nxui_window_create`; the app draws into the window's shared buffer and the
loop sleeps until an event arrives, so an idle app costs nothing.  Clicks
and pointer motion arrive in window coordinates.  There is no
full-screen framebuffer fallback: if the window server is not running,
`nxui_run` logs the error and returns.  When the same binary is linked into
the desktop shell and the shell has called `reox_ffi_init()`, `nxui_run`
only registers the window and returns.

```reox
extern fn nxui_window_set_resizable(window: int, on: bool) -> int;
```

lets the user tile and resize the window (before `nxui_run`; default off).
On a resize the layout is redone at the new size; the app needs no code
for it.  Titles longer than 63 bytes are cut at a UTF-8 boundary (logged).

#### Changing the widget tree while the app runs

```c
int64_t nxui_insert(nxui_handle_t container, nxui_handle_t child, int64_t index);
int64_t nxui_remove(nxui_handle_t container, nxui_handle_t child);
int64_t nxui_widget_destroy(nxui_handle_t widget);
int64_t nxui_on_update(nxui_update_handler_t handler, int64_t token);
int64_t nxui_window_on_resize(nxui_handle_t window, nxui_resize_handler_t handler, int64_t token);
int64_t nxui_window_width(nxui_handle_t window);
int64_t nxui_window_height(nxui_handle_t window);
```

- `nxui_remove` takes a widget out of its container; it stays alive and can
  be inserted again. `nxui_widget_destroy` frees a widget that is in no
  container, with everything in it. All handles into the freed tree are
  refused afterwards as stale, and their slots are used again.
- A click handler runs while the renderer walks the tree, so `nxui_insert`,
  `nxui_remove`, `nxui_widget_destroy` and `nxui_window_set_root` are
  refused there. Do them in the update handler: `nxui_on_update` registers
  one function that NxUI calls after the events of a turn are handled and
  before the window is drawn.
- The resize handler is called when the window is first shown and after
  every change of its size, and is followed by the update handler.
- `nxui_window_set_root` on a window that already has a root destroys the
  old root and releases its handles.

Host test: `tests/userland/nxuitree` (`make test`, no reoxc needed).

Formatting helpers (`nxui_format_number`, `nxui_format_input`,
`nxui_concat`) predate REOX string operations; new code can use string
interpolation and `+` instead.  Their results live in a ring of 8 static
buffers (see the header) and are copied into REOX strings on return.

### What compiles for `--target neolyx` today

Checked on 2026-10-30 against the REOX main branch with `--target neolyx`
and `gcc -std=c11 -ffreestanding -nostdinc` (every `tests/spec` example of
the REOX repo passes the same check in its test suite):

* functions, `pub fn`, `const`, globals, `struct`, `variant`, `protocol`,
  generics, `import`;
* `layer` with fields and methods; a method without `self` is a
  `static fn` and is called as `Keypad.key(...)` (C name `Keypad_key`);
* `if`, `while`, `match` (lowered to `switch`/`if`), `break`, `return`;
* string interpolation `"v=\(v)"` and `+`, `len(s)`, arrays with
  `push(a, x)` / `len(a)`, `print` / `println` of any scalar,
  `sqrt` / `floor` and the other math builtins.

Not yet (see `REOXC_REQUIREMENTS.md` section 3): `as` casts, `fn(...)`
types in parameters (so no closures into NxUI), `.len()` / `.push()` method
syntax, and `panel` (its generated C uses an `rx_app_t` API that the runtime
does not declare, so the C build fails).  `panel`, `layer`, `action`,
`signal` and `bind` are keywords.

### Diagnostics

reoxc exits 1 on any error diagnostic and writes no output file, so `make`
never links stale C.  `tools/reoxc-neolyx` still deletes the output on a
failure, which covers older reoxc builds that exited 0.

## Logging

Every validation failure in `reox_ffi.c` and `nxui.c` is written to the
serial console through `SYS_DEBUG_PRINT` with a `[REOX_FFI]` or `[NXUI]`
prefix, recorded in `reox_ffi_last_error()`, and counted.  `nxui_run`
returns the number of bridge errors raised during the run.

## Status

| Item | State |
|---|---|
| `%.c: %.rx` rule, flags, support objects | done |
| `reox_ffi.c` complete (no stubs) | done |
| Calculator.app in REOX, freestanding ELF | builds (`make -C desktop/apps/Calculator.app`) |
| `librx_neolyx.a` | built by `make reox-runtime` (REOX `reox-lang/runtime`, `make neolyx`); linked by every app |
| `reoxc --target neolyx` | done in REOX; the wrapper detects it and calls reoxc natively |
| Calculator host engine test | `make -C desktop/apps/Calculator.app test` (needs `librx_linux.a`: `make -C $REOX_ROOT/reox-lang/runtime linux`) |
| NxUI app in its own window | done: `tests/userland/nxuitest` (NxUI C API, no reoxc needed) runs as a window in QEMU; clicks, keys, resize and close work |
| Launch from the desktop in QEMU | the app drawer launches programs in `/apps`; Calculator.app is not on the image yet (it needs reoxc to build) |
