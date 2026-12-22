# NeolyxOS TODO

**Last updated:** 2026-12-07

Open work only. The beta plan, with owners, states and dates, is
[docs/beta/workstreams.md](docs/beta/workstreams.md) (rendered as
[docs/tracker.html](docs/tracker.html)); what already works is in
[docs/STATUS.md](docs/STATUS.md). When this list and the plan disagree, the
plan wins. Kernel and ABI items need the project owner's sign-off before code
lands (see CLAUDE.md).

## Beta: in progress (sessions started 2026-12-07)

- [ ] Anonymous `mmap` / `munmap` (S3, S4): declared in `syscall.h`, not registered
- [ ] Userspace shell in Terminal over a PTY (S3, S5): PTY calls 60 to 67 are declared, not registered
- [ ] `.nxpkg` install and app bundles, signed install from a local file (S7)
- [ ] Shutdown powers off and flushes files (S9)

## Beta: waiting on the owner

- [ ] Display security: only the window server may use `fb.map`, `fb.flip`, `cursor.set`, `input.poll` (S1, proposal `docs/desktop/proposals/display-security-and-protocol-1.1.md`)
- [ ] RAM above 4 GB (S9, decision D7)
- [ ] UEFI loader without gnu-efi (S9, decision D8)
- [ ] Network stack design review (N, #80)
- [ ] USB input and storage: resume or keep paused (S8)
- [ ] License text matches file headers
- [ ] Approve or change the proposed beta dates in the plan

## Beta: not started or partly done

- [ ] AHCI: a command timeout must be an error, not success (`ahci_issue_command()`)
- [ ] `SYS_INFO`: zero `sysinfo_t` before copying it to user space
- [ ] Setup creates the account (today the password is discarded)
- [ ] Settings, Text Editor and Task Manager as their own processes (S2); fill or remove the 6 placeholder dock apps
- [x] HTTP client library (`lib/nxhttp`) and a root store on the image (S6, decision D5: Mozilla/CCADB list, `config/root-store/`)
- [ ] Update channel for the shipped root certificates (they change only with a new image)
- [ ] A recorded low-end VM run, 1 CPU and 1 GiB (`scripts/regression.sh`, profile `low`)
- [ ] Per-process socket table (today one global table in the network stack)
- [ ] Per-process input routing (today the first process to poll takes each event)

## After the beta

- [ ] Native GPU drivers (Intel first); virtio-gpu hardware cursor (G3.3)
- [ ] 3D / Vulkan for games
- [ ] SMP and kernel threads (`docs/kernel/proposals/threads.md`)
- [ ] NXGame on surfaces with per-process sessions and a real present
- [ ] H.264 and sound output for NXVideo
- [ ] Bring-up on two reference machines

**Copyright (c) 2025-2026 KetiveeAI**
