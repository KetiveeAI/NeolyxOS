# Release trial, 2026-12-24

Three full runs of `scripts/make_release.sh` (A to C) and one low regression
(D), to try the script and to check the RC1 list. **None of A to C passed as a
whole**, so the script wrote no image and there is no candidate. **Run D
passed.** Host: 20 CPUs, GCC 15.2.0, QEMU 10.2.1 with KVM, shared
with other test VMs.

| | Run A | Run B |
| --- | --- | --- |
| Commit | f90f980 (`claude/rc1-trusted-tests`, merged as #148) | 92d46ac (this branch on `main` at 1379f76, #150) |
| Build, image, loader from source, image contents, registry | PASS | PASS |
| Regression | **FAIL**, see below | **NOT RUN**: port 8080 was in use by another regression |
| Setup, sign-in and lock screen | PASS, 51 checks | PASS, 51 checks |
| Shut Down and Restart | PASS, 7 checks | PASS, 7 checks |
| Power cut during an app install | PASS, 5 cut points | PASS, 5 cut points |
| Removing an app | PASS | PASS |
| Store downloads, Store app | PASS | PASS |

Run A's regression:

| Part | Result |
| --- | --- |
| Host tests | 81 passed, 0 failed (`nxcrypto_ct_test` skipped, no valgrind) |
| `low`: 1 CPU, 1 GiB | PASS, 25 program runs; desktop up in 12 s, 0.7% CPU idle, 11 MiB not returned |
| `normal`: 2 CPUs, 4 GiB | PASS, 24 program runs; desktop up in 12 s, 0.5% CPU idle, 11 MiB not returned |
| Notes text not logged, browser and boot menu, Rescue, boot menu without a password, Erase and Start Over | PASS |
| Settings as its own process | **Not finished**: 20 of 20 checks of the first start passed; the second start waited 900 s for another VM and gave up |

An earlier `low` run on 92a7f4c failed in one place: `tlstest` got no DNS answer
for one public site. 3100 lookups in a VM with a packet capture were all
answered, so the answer was lost outside the VM; the test now asks again after
a timeout.

## Run C: bf9427c

`main` at aa1a4a0 (#161) with the release documents and script. Everything passed
except one part of the regression: both VM sizes, 90 host tests, notes, browser,
Rescue, boot menu, Erase, Settings, setup (51 checks), power, power cut, removing
an app, the desktop after a crash, and both store tests. The installer test
stopped before it started, because it built a tool that #157 had removed (#162).

## Run D: 12c6829, `scripts/regression.sh --profiles low`

The kernel, loader and apps are those of `main` at 44b100e (#163).
**Overall: PASS**: 92 host tests, 25 program runs, notes, browser, Rescue, boot
menu, Erase and Start Over, installer, Settings.

The run before it, on the same image, failed in one place: the Erase test waited
for the log line "Overwriting" to cut the power. Rescue prints that line only
when a turn of its work ends in that phase, so it can be missing although
everything is erased. With the old line the scenario failed in 1 of 3 repeats
(limit 120 s instead of 40). It now waits for the first filler file: 6 of 6
passed, and run D.

**Not covered:** `normal` with memory protection step 1 (#160); a regression and
power cuts on NXFS; virtio-gpu; real hardware.

**Known to fail at random:** `classtest` at 1 CPU, about 1 round in 6, because of
ops #742. It passed in these runs. Fixed on 2026-12-25.

**Changed in the script because of this:** it waits up to 90 minutes before each
step for other VMs, for memory and for ports 8080 and 8443, and
`scripts/regression.sh` has `--wait-vm`.
