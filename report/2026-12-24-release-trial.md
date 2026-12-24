# Release trial, 2026-12-24

Two full runs of `scripts/make_release.sh` to try the script and to check the
RC1 list. **Neither is a candidate, and neither passed as a whole**, so the
script wrote no image. Host: 20 CPUs, GCC 15.2.0, QEMU 10.2.1 with KVM, shared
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

**Not covered:** everything merged after 92d46ac, above all the installer (#152,
#153, #157), the desktop restart (#155, #156, #159) and memory protection step
1 (#160); a regression on NXFS; virtio-gpu; real hardware.

**Known to fail at random:** `classtest` at 1 CPU, about 1 round in 6, because of
ops #742. It passed in these runs.

**Changed in the script because of this:** it waits up to 90 minutes before each
step for other VMs, for memory and for ports 8080 and 8443, and
`scripts/regression.sh` has `--wait-vm`.
