# NeolyxOS regression on main (2026-12-22)

Commit 1381f85 (`main` after PR #89), clean worktree plus changes to test
scripts and documents only. Built with GCC 15.2.0 and binutils 2.46 using
`./build_all.sh --werror` and `./rebuild_image.sh`. QEMU with KVM and OVMF on a
20-CPU Intel i5-13600K host with 31 GiB of RAM.

**Result: everything passed. This is the first recorded low-end result.** No
test failed, so none had to be repeated to tell a real failure from a flaky one.

| Check | Result |
|---|---|
| Syscall registry | PASS |
| Host tests with the GCC 15 error flags | PASS: 38 passed, 0 failed, 1 skipped (`nxcrypto_ct_test`, valgrind not installed) |
| Kernel, desktop, programs, image | PASS |
| Boot loader from source | **Does not build here**; the image uses the committed `boot/BOOTX64.EFI` |
| VM `low`: 1 vCPU, 1 GiB | PASS, two runs |
| VM `normal`: 2 vCPU, 4 GiB | PASS |
| Setup creates the account, and it survives a reboot (1 vCPU, 1 GiB) | PASS, 12 of 12 checks |
| Shut Down and Restart keep files and end the machine | PASS, 7 of 7 checks |

## Measurements

| Measure | `low`, run 1 | `low`, run 2 | `normal` |
|---|---|---|---|
| Boot to desktop | 4 s | 4 s | 4 s |
| CPU used while idle (share of the virtual CPUs) | 1.9% | 2.0% | 0.8% |
| Frame draw with nxwtest's windows open, average / worst | 1 / 2 ms | 2 / 4 ms | 1 / 2 ms |
| Frame draw under CPU load, average / worst | 3 / 8 ms | 3 / 5 ms | 3 / 6 ms |
| Free memory at boot | 717 MiB | 717 MiB | 3789 MiB |
| Memory not returned after the tests, one window still open | 9 MiB | 9 MiB | 9 MiB |
| Desktop survived everything | yes | yes | yes |

Memory pressure (`memstress`, `low` only), both runs: 10 child programs reached
64 MB, the next was refused, the warnings came and cleared, and the desktop
kept running.

## Test programs

- Both profiles: memprobe, fdtest, shmtest, ipc_test, fbtest, classtest,
  nettest, tlstest, wintest, nxwtest, nxgpudemo, cxxhello, nxuitest, cpuhog,
  mmaptest, ptytest, bustest, nxvideodemo.
- `low` only: memstress.

In `low` run 1, mmaptest, ptytest, bustest and nxvideodemo ran in a separate
boot of the same image. The page faults in the logs are in ordinary test
programs, several of which crash a child on purpose; the kernel and the desktop
did not fault.

## What limits these results

- **Other sessions were running VMs and builds.** The host had 1 to 4 VMs during
  `low` run 1 and up to 7 around the `normal` run; `low` run 2 had the only VM.
  Load average 3 to 28, never less than 8 GiB available. The timings may therefore be worse
  than on a quiet machine. The pass results are not affected.
- **`low` run 1 skipped the checks that need a server on the host** (one part of
  nettest, two of tlstest), because nothing was listening. The `normal` run
  covered them, and so did `low` run 2,
  which skipped nothing.
- **nxuitest passes on its automatic checks.** Its last part needs a person.
- Not tested: real hardware, installing to a second disk, app installs, how long
  file writes take (ops #604), sound, Wi-Fi.

## Changes to the test scripts

- `scripts/regression.sh` now also runs mmaptest, ptytest, bustest and
  nxvideodemo, starts the two host-side test servers itself, and lists every
  check skipped inside a passing test.
- `scripts/qemu_run.sh` waits up to 15 minutes for other VMs to finish before it
  starts (`--wait-vm`), and records it when one is still running.

`main` moved to 057d868 (#94, `sdk/libc` only) while this ran. The host tests and
the registry check passed again on that commit; the VM runs were not repeated.
Nine pull requests were open that evening (#95 to #103); these results do not
cover them.

The logs are in `build/regression/2026-12-22-*` in the worktree that ran this;
they are not committed.
