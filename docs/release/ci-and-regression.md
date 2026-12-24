# CI, boot image contents and regression runs

**Owner:** stream S10 (release, CI and integration).

Every check below is a script in the repository, so a CI failure can be
reproduced locally with the same command.

## What CI runs on every pull request

Workflow: `.github/workflows/ci.yml`, on every pull request to `main`, every
push to `main`, and by hand (`workflow_dispatch`).

| Job | Command | Fails when |
|-----|---------|------------|
| Syscall registry | `scripts/check_syscall_registry.sh` | a number is registered twice, in an unallocated range or above `SYS_MAX`; a number the registry lists as in use is missing; `SYS_MAX != NX_SYSCALL_MAX` |
| Build | `./build_all.sh --werror`, `./rebuild_image.sh`, `make -C boot` | any C file fails with the GCC 15 error flags, the loader does not build from source, or an image program is missing |
| Host tests | `scripts/run_host_tests.sh --werror` | a test in `tests/host/` fails, nothing in the script runs a new test file, or the desktop preview harness (`desktop/tools/preview`) does not build and render a frame |
| QEMU boot smoke | `scripts/qemu_run.sh --run fdtest --run wintest:300` | the desktop does not reach `[DESKTOP] Initial render complete`, the kernel halts, the desktop exits, or a test does not print `RESULT: PASS` |

The GCC 15 error flags are `-Werror=implicit-function-declaration
-Werror=implicit-int -Werror=int-conversion -Werror=incompatible-pointer-types`.
GCC 15 treats these as errors by default and the owner's machine runs it;
CI runs GCC 13 with the flags. `./build_all.sh --werror` (or `NX_WERROR=1`)
passes them to every Makefile through `CC`, so no Makefile changes.

The smoke job uses KVM when the runner offers it and TCG otherwise. Its
serial log, summary and screenshot are kept as the `qemu-smoke` artifact.

## Programs on the boot image

`config/image-apps.list` lists every program installed on the image, one
per line: build folder, built file, path on the image. `build_all.sh`
builds each one (`make -B -C <folder>`) and `rebuild_image.sh` copies it.
Streams add their own programs by appending a line in their own PR; the
scripts never need editing for a new program. Image paths must start with
`/apps/` or `/System/`; a bad line stops the build.

## Booting and testing headless

```
./build_all.sh --werror && ./rebuild_image.sh
scripts/qemu_run.sh --cpus 2 --mem 4G --run fdtest --run shmtest --screenshot
```

`qemu_run.sh` boots a private copy of the image with the Setup marker
(`/System/Config/setup_complete.nlc`) added, waits for the desktop, then
starts each `--run` program from the app drawer with the QEMU monitor's
`sendkey` and waits for its `RESULT:` line. Results go to
`build/qemu-run/summary.txt` (key=value lines) and `serial.log`. Faults in
ordinary processes are counted, not failed, because several tests crash a
child on purpose. `--help` lists every option.

### A disk with partitions

`neolyx.img` is one FAT32 volume without partitions. An installed system is on a
GPT disk (`docs/kernel/proposals/installer.md`, "The disk contract"). To test one:

```
scripts/make_gpt_image.sh --setup-done --fs nxfs build/gpt-nxfs.img
scripts/make_gpt_image.sh --setup-done --fs fat build/gpt-fat.img
scripts/qemu_run.sh --mem 2G --image build/gpt-nxfs.img --port 3 --disk 0:neolyx.img --keep-disks
```

`--port` is the AHCI port of the disk it starts from, `--disk PORT:FILE` attaches
another one, and `--keep-disks` leaves both in the output folder. The kernel's
`[BOOTVOL]` lines in `serial.log` say what it found and mounted. To read or
check an NXFS partition of an image on this machine, build `tools/nxfs` (`make -C
tools/nxfs`) and use `tools/nxfs/build/nxfs ls`, `get` or `check` with the image; it
finds the partition itself.

## Regression on main (twice a week)

```
scripts/regression.sh [--skip "nettest"]
scripts/regression.sh --fs nxfs
```

The second line is the same set with the system on an NXFS partition, as on an
installed disk (`docs/filesystem/nxfs-as-root.md`). Both must pass. `--normal-mem 2G`
is for a machine that cannot spare 4 GB, and `NEOLYX_VMS=1` in the environment keeps
the Python tests to one VM at a time.

Runs the registry check, host tests and the `--werror` build, then boots
two VM profiles (owner decision 2026-11-01: VMs first, low resources
matter):

| Profile | vCPU | RAM |
|---------|------|-----|
| `low` | 1 | 1 GiB |
| `normal` | 2 | 4 GiB |

Each boot measures time to the desktop and the host CPU QEMU uses while the
desktop is idle, takes memory snapshots with `tests/userland/memprobe`
(`mem.stats`) before and after the tests and after memory pressure, runs
every in-QEMU test, reads the desktop's `[DESKTOP] Frames:` lines for frame
draw time while idle, with `nxwtest`'s windows open and under `cpuhog`, and
runs `memstress` to check the desktop survives memory pressure. It writes
`build/regression/<date>/report.md`. S10 posts the report and keeps the
logs in `/mnt/project-files/beta-plan/S10/`.

It starts the two host-side servers that `nettest` and `tlstest` use, on ports
8080 and 8443 of 127.0.0.1, and lists every check a passing test skipped. When
one of the ports is taken it stops before the build and says by which program:
another run's server has other certificates and other answers. Run one VM at a time: `qemu_run.sh` waits up
to 15 minutes for other VMs to finish (`--wait-vm`).

`nettest` needs outside DNS from the VM; skip it with `--skip nettest` on a
host that has none and say so in the report. `nxuitest`'s last part needs a
person, so the regression only waits for its automatic checks.

A red `main` stops merges until it is fixed (beta plan, section 3.4).
