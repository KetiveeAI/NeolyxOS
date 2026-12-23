# Store

Shows the apps of the signed catalogue and gets them onto this computer.
Installed as `/apps/Store` and `/bin/store-fetch` (`config/image-apps.list`).
Design: `docs/desktop/proposals/store-client.md`; files and rules:
`System/Library/Specs/nxstore.md`; opening the real store:
`docs/beta/store-setup.md`.

| Part | What it does |
| --- | --- |
| `src/store_model.c` | What is shown, what a button does, the order of downloads and requests, every message. No window, no system calls |
| `src/store_view.c` | The window |
| `fetch/` | `/bin/store-fetch`, one download per run, and `fetch_client.c`, which starts and follows it |
| `desktop/viewhost/store/store_main.c` | The program: files, time, NXBus. Built by `desktop/viewhost/Makefile` |

The Store has no rights of its own. The desktop checks both lists and every
package again, asks the user before it installs, and applies App Permissions
("Talk to other apps"). Apps are removed in the app drawer.

It contacts the server when it is opened, on Check for Updates and for a
download. Searches stay on the computer. There is no account, no identifier
and no report.

**No Open button yet.** The design has one. An app the Store starts itself
would run without an app id, so the user's App Permissions for it would not
apply (`desktop_spawn_tracked`). Installed apps say "Installed" and are
started from the app drawer until the desktop has a request to start an
installed app; adding one is the owner's decision.

Tests: `store_model_test`, `store_view_test` and `nxfetch_test` in
`scripts/run_host_tests.sh`; `scripts/qemu_store_test.py` (downloads) and
`scripts/qemu_store_app_test.py` (the whole way) in QEMU.
