#!/bin/bash
#
# NeolyxOS - full regression on the current tree, with VM performance
# numbers. S10 runs it on main twice a week and posts the report.
#
# Steps:
#   1. syscall registry check, host tests (GCC 15 error flags)
#   2. ./build_all.sh --werror and ./rebuild_image.sh
#   3. for each VM profile, one QEMU boot that:
#        - measures boot time to the desktop and idle host CPU,
#        - takes a memory snapshot (memprobe),
#        - runs every in-QEMU test from the app drawer,
#        - takes a memory snapshot after the apps closed,
#        - runs cpuhog (frame time under CPU load),
#        - runs memstress (survival under memory pressure; low profile
#          only: its 40 x 64 MiB children cannot fill a 4 GiB VM),
#        - takes a last memory snapshot.
#   4. scripts/qemu_notes_log_test.sh: note text stays out of the serial log
#   5. scripts/qemu_settings_test.sh: Settings changes, keeps and survives
#   6. scripts/qemu_browser_app_test.py: the browser is an ordinary app, and
#      the F2 boot menu takes the keyboard and starts the desktop
#   7. scripts/qemu_rescue_test.py: NeolyxOS Rescue from the boot menu
#   8. scripts/qemu_boot_menu_test.py: nothing behind the boot menu shows or
#      changes personal files without the password
#   9. scripts/qemu_erase_test.py: Erase and Start Over leaves nothing
#      personal on the disk, also when the power is cut
#  10. scripts/qemu_install_test.py: installs on an empty disk and starts from
#      it alone, on another port and beside the install disk
#  11. writes report.md and keeps every log.
#
# VM profiles (owner decision 2026-11-01: VMs first, low resources matter):
#   low     1 vCPU, 1 GiB
#   normal  2 vCPU, 4 GiB
#
# Usage: scripts/regression.sh [--out DIR] [--profiles "low normal"]
#                              [--skip-build] [--skip "test ..."] [--fs nxfs]
#                              [--normal-mem SIZE] [--wait-vm SEC]
#   --normal-mem  RAM of the "normal" VM (default 4G), for a build machine
#            with little to spare. The report names the size used.
#   --fs     nxfs: every VM starts from a disk as the installer leaves it, with
#            a FAT32 EFI partition and the system on NXFS (scripts/
#            make_gpt_image.sh), and the volume is checked for damage after
#            each run. Default: fat, one FAT32 volume. Both must pass.
#   --skip   leave tests out, for example "nettest tlstest" on a host without
#            outside DNS; skipped tests are listed in the report
#   --wait-vm SEC  how long a step waits for other VMs to end (default: 900);
#            after that the step fails. Given, it also waits that long for the
#            two ports; without it a port in use ends the run at once
# Exit status: 0 when everything passed, 1 otherwise.
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
STAMP="$(date -u +%Y-%m-%d-%H%M)"
OUT="$ROOT/build/regression/$STAMP"
PROFILES="low normal"
SKIP_BUILD=0
SKIP_TESTS=""
FS=fat
NORMAL_MEM=4G
WAIT_VM=900
WAIT_PORT=0

while [ $# -gt 0 ]; do
    case "$1" in
        --out)        [ $# -ge 2 ] || { echo "--out needs a folder" >&2; exit 2; }; OUT="$2"; shift 2 ;;
        --profiles)   [ $# -ge 2 ] || { echo "--profiles needs names" >&2; exit 2; }; PROFILES="$2"; shift 2 ;;
        --skip-build) SKIP_BUILD=1; shift ;;
        --skip)       [ $# -ge 2 ] || { echo "--skip needs test names" >&2; exit 2; }; SKIP_TESTS="$2"; shift 2 ;;
        --normal-mem) [ $# -ge 2 ] || { echo "--normal-mem needs a size" >&2; exit 2; }; NORMAL_MEM="$2"; shift 2 ;;
        --fs)         [ $# -ge 2 ] || { echo "--fs needs fat or nxfs" >&2; exit 2; }; FS="$2"; shift 2 ;;
        --wait-vm)    [ $# -ge 2 ] || { echo "--wait-vm needs seconds" >&2; exit 2; }; WAIT_VM="$2"; WAIT_PORT="$2"; shift 2 ;;
        -h|--help)    sed -n '2,/^# Copyright/p' "$0"; exit 0 ;;
        *)            echo "unknown option: $1" >&2; exit 2 ;;
    esac
done
case "$WAIT_VM" in ''|*[!0-9]*) echo "--wait-vm must be a number of seconds" >&2; exit 2 ;; esac
for p in $PROFILES; do
    case "$p" in low|normal) ;; *) echo "unknown profile '$p' (low, normal)" >&2; exit 2 ;; esac
done
case "$FS" in fat|nxfs) ;; *) echo "unknown file system '$FS' (fat, nxfs)" >&2; exit 2 ;; esac

# nettest and tlstest check against servers on this machine (10.0.2.2 in the
# VM), at fixed ports. Both are started below, on the loopback address only.
# A server that is already there belongs to someone else, with other
# certificates and other answers: stop before the build, not after it.
wants() { case " $SKIP_TESTS " in *" $1 "*) return 1 ;; *) return 0 ;; esac; }
need_port() {   # need_port PORT TEST
    local t0=$SECONDS
    while :; do
        nc -z 127.0.0.1 "$1" 2>/dev/null || return 0
        [ $((SECONDS - t0)) -lt "$WAIT_PORT" ] || break
        sleep 2
    done
    {
        echo "[REGRESSION] ERROR: port $1 on 127.0.0.1 is in use, and $2 needs it for this run's own server."
        ss -Hltnp "sport = :$1" 2>/dev/null | sed 's/^/[REGRESSION]   /'
        echo "[REGRESSION] Wait until that program ends, or leave the test out with --skip \"$2\"."
    } >&2
    exit 2
}
command -v nc > /dev/null 2>&1 || { echo "'nc' not found" >&2; exit 2; }
wants nettest && need_port 8080 nettest
wants tlstest && need_port 8443 tlstest

mkdir -p "$OUT" || { echo "cannot create $OUT" >&2; exit 1; }
cd "$ROOT" || exit 1
REPORT="$OUT/report.md"
STATUS=0
log() { echo "[REGRESSION] $*"; }

# Tests run in each boot, in order. NAME:TIMEOUT[:TEXT] as for qemu_run.sh.
# nxuitest's last part needs a person, so it passes once its automatic
# checks are done and its window is open.
TESTS=(
    memprobe:60
    fdtest:120 bigwrite:120 shmtest:120 ipc_test:120 fbtest:120 sectest:120 classtest:300
    nettest:240 tlstest:240
    wintest:300 nxwtest:300 cliptest:240
    nxgpudemo:300
    cxxhello:300
    mmaptest:180 ptytest:180 proctest:300 bustest:120 nxvideodemo:120
    "nxuitest:300:window open: click the buttons"
    memprobe:60
    "cpuhog:120:kloops in 20 s"
    "memstress:600:[MEMSTRESS] done:"
    memprobe:60
)

# Keyboard and pointer input for tests that need it (qemu_run.sh --input).
# cxxhello: three keys and a click in its window (centred under the
# pointer), then a click on its close button (209,-200 from there).
# sectest: a key and pointer movement (and back) that it must not see.
# cliptest: copy, paste in a second window, paste back in the first.
INPUTS=(
    "sectest:[SECTEST] polling for input:sendkey a;mouse_move 40 30;mouse_move -40 -30;sendkey b"
    "cliptest:[CLIPTEST] ready for copy:sendkey ctrl-c"
    "cliptest:[CLIPTEST] ready for the first paste:sendkey ctrl-v"
    "cliptest:[CLIPTEST] ready for the second paste:sendkey ctrl-v"
    "cxxhello:[CXXHELLO] ready for input:sendkey h;sendkey i;sendkey x;mouse_move 12 8;mouse_button 1;mouse_button 0;mouse_move 100 -100;mouse_move 109 -100;mouse_button 1;mouse_button 0"
)

COMMIT="$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
BRANCH="$(git rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)"
{
    echo "# NeolyxOS regression $STAMP"
    echo
    echo "Commit \`$COMMIT\` on \`$BRANCH\`. Host: $(nproc) CPUs, GCC $(gcc -dumpfullversion 2>/dev/null || echo '?')."
    [ "$FS" = nxfs ] && echo && echo "System on NXFS, in a partition of a GPT disk."
    [ -n "$SKIP_TESTS" ] && echo && echo "Skipped on purpose: $SKIP_TESTS."
    echo
} > "$REPORT"

# ---- 1. Registry and host tests ----
if scripts/check_syscall_registry.sh > "$OUT/registry.log" 2>&1; then reg=PASS; else reg=FAIL; STATUS=1; fi
if scripts/run_host_tests.sh --werror --out "$OUT/host-tests" > "$OUT/host-tests.log" 2>&1; then host=PASS; else host=FAIL; STATUS=1; fi
log "registry $reg, host tests $host"

# ---- 2. Build ----
build=skipped
if [ "$SKIP_BUILD" -eq 0 ]; then
    if ./build_all.sh --werror > "$OUT/build.log" 2>&1 && ./rebuild_image.sh >> "$OUT/build.log" 2>&1; then
        build=PASS
    else
        build=FAIL; STATUS=1
    fi
    # The build rewrites committed artifacts; leave the tree as it was.
    git checkout -- desktop/bin/neolyx-desktop 2>/dev/null || true
fi
log "build $build"

# The disk image the VMs start from
IMAGE="$ROOT/neolyx.img"
if [ "$FS" = nxfs ]; then
    IMAGE="$OUT/nxfs.img"
    if ! { make -C tools/nxfs && scripts/make_gpt_image.sh --fs nxfs --size 800 "$IMAGE"; } > "$OUT/nxfs-image.log" 2>&1; then
        echo "[REGRESSION] ERROR: cannot make the NXFS image, see $OUT/nxfs-image.log" >&2
        exit 1
    fi
    # The tests prepare and read their disks with mtools; these do it on NXFS
    export PATH="$ROOT/scripts/lib/nxfs-tools:$PATH"
fi

{
    echo "| Check | Result |"
    echo "|---|---|"
    echo "| Syscall registry | $reg |"
    echo "| Host tests (GCC 15 flags) | $host ($(tail -1 "$OUT/host-tests.log" | sed 's/^\[HOST-TESTS\] //')) |"
    echo "| Build with GCC 15 flags | $build |"
    echo
} >> "$REPORT"

# ---- 3. VM profiles ----
# frames <serial> <first-last>: "avg_draw_ms max_draw_ms frames_drawn seconds"
# from the desktop's "[DESKTOP] Frames:" lines in that line range.
frames() {
    local serial="$1" range="$2"
    [ -n "$range" ] || { echo "- - - -"; return; }
    sed -n "${range%-*},${range#*-}p" "$serial" | tr -d '\r' | awk '
        /^\[DESKTOP\] Frames:/ {
            for (i = 1; i <= NF; i++) {
                if ($i == "in" && $(i+2) == "ms:") ms += $(i+1)
                if ($i == "draw" && $(i+2) == "ms,") { d = $(i+1); sum += d; n++; if (d > max) max = d }
                if ($i == "full," ) drawn += $(i-1)
                if ($i == "partial") drawn += $(i-1)
            }
        }
        END {
            if (n == 0) { print "- - - -"; exit }
            printf "%.0f %d %d %.0f\n", sum / n, max, drawn, ms / 1000
        }'
}

summary_get() { grep -m1 "^$2=" "$1" 2>/dev/null | cut -d= -f2-; }

# memprobe line n (1-based) from a serial log: "free_kb user_kb level"
memprobe() {
    grep -a '^\[MEMPROBE\] free_kb=' "$1" | tr -d '\r' | sed -n "${2}p" | awk '{
        for (i = 2; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] }
        printf "%s %s %s %s\n", v["free_kb"], v["user_kb"], v["shm_kb"], v["level"]
    }'
}

# The servers for nettest and tlstest. The tests skip those checks when
# nothing listens, so a server that is not up stops the run.
SERVER_PIDS=()
stop_servers() { [ ${#SERVER_PIDS[@]} -gt 0 ] && kill "${SERVER_PIDS[@]}" 2>/dev/null; }
trap stop_servers EXIT
PKI=tests/userland/tlstest/build/pki
start_server() {    # start_server TEST PORT LOG COMMAND...
    local test="$1" port="$2" out="$3" pid
    shift 3
    need_port "$port" "$test"       # taken since the start?
    "$@" > "$out" 2>&1 &
    pid=$!
    SERVER_PIDS+=("$pid")
    for _ in $(seq 50); do
        kill -0 "$pid" 2>/dev/null || break
        nc -z 127.0.0.1 "$port" 2>/dev/null && kill -0 "$pid" 2>/dev/null && return 0
        sleep 0.1
    done
    echo "[REGRESSION] ERROR: the server for $test did not start on port $port:" >&2
    tail -5 "$out" >&2
    exit 1
}
mkdir -p "$OUT/www"
wants nettest && start_server nettest 8080 "$OUT/http-server.log" \
    python3 -I -m http.server 8080 --bind 127.0.0.1 --directory "$OUT/www"
wants tlstest && start_server tlstest 8443 "$OUT/tls-server.log" \
    python3 -I tests/userland/tlstest/tls_server.py "$PKI"

for p in $PROFILES; do
    case "$p" in
        low)    cpus=1; mem=1G ;;
        normal) cpus=2; mem="$NORMAL_MEM" ;;
    esac
    dir="$OUT/vm-$p"
    args=(--wait-vm "$WAIT_VM" --image "$IMAGE" --cpus "$cpus" --mem "$mem" --boot-timeout 600 --idle 30 --screenshot --out "$dir")
    for t in "${TESTS[@]}"; do
        skip=0
        [ "$p" != low ] && [ "${t%%:*}" = memstress ] && skip=1
        for x in $SKIP_TESTS; do [ "${t%%:*}" = "$x" ] && skip=1; done
        [ $skip -eq 0 ] && args+=(--run "$t")
    done
    for i in "${INPUTS[@]}"; do args+=(--input "$i"); done
    log "VM profile $p: $cpus vCPU, $mem"
    if scripts/qemu_run.sh "${args[@]}" > "$OUT/vm-$p.log" 2>&1; then vm=PASS; else vm=FAIL; STATUS=1; fi
    s="$dir/summary.txt"
    serial="$dir/serial.log"
    log "VM profile $p: $vm"

    read -r idle_avg idle_max idle_frames idle_secs <<< "$(frames "$serial" "$(summary_get "$s" idle_lines)")"
    read -r win_avg win_max _ _ <<< "$(frames "$serial" "$(summary_get "$s" run_nxwtest_lines)")"
    read -r hog_avg hog_max _ _ <<< "$(frames "$serial" "$(summary_get "$s" run_cpuhog_lines)")"
    read -r m0_free m0_user _ _ <<< "$(memprobe "$serial" 1)"
    read -r m1_free m1_user _ _ <<< "$(memprobe "$serial" 2)"
    read -r m2_free m2_user _ m2_level <<< "$(memprobe "$serial" 3)"
    delta1="-"; delta2="-"
    [ -n "${m0_free:-}" ] && [ -n "${m1_free:-}" ] && delta1=$(( (m0_free - m1_free) / 1024 ))
    [ -n "${m0_free:-}" ] && [ -n "${m2_free:-}" ] && delta2=$(( (m0_free - m2_free) / 1024 ))
    desktop_up=yes
    [ "$(summary_get "$s" system_down)" = "yes" ] && desktop_up=no

    {
        echo "## VM \`$p\`: $cpus vCPU, $mem RAM ($(summary_get "$s" accel)) - $vm"
        echo
        echo "| Measure | Value |"
        echo "|---|---|"
        echo "| Boot to desktop | $(summary_get "$s" boot_ready_s) s |"
        echo "| Idle host CPU (QEMU, 30 s) | $(summary_get "$s" idle_host_cpu_pct)% |"
        echo "| Idle desktop frames | ${idle_frames:-?} drawn in ${idle_secs:-?} s, draw avg ${idle_avg:-?} ms, max ${idle_max:-?} ms |"
        echo "| Frame draw with nxwtest's windows open | avg ${win_avg:-?} ms, max ${win_max:-?} ms |"
        echo "| Frame draw under cpuhog | avg ${hog_avg:-?} ms, max ${hog_max:-?} ms |"
        echo "| Free memory at boot | $(( ${m0_free:-0} / 1024 )) MiB (user processes $(( ${m0_user:-0} / 1024 )) MiB) |"
        echo "| Free memory lost after the tests (nxuitest's window is still open) | $delta1 MiB |"
        if [ "$p" = low ]; then
            echo "| Free memory lost after memstress | $delta2 MiB (level ${m2_level:-?}) |"
        else
            echo "| Free memory lost by the end (cpuhog) | $delta2 MiB (level ${m2_level:-?}) |"
        fi
        echo "| Desktop survived everything | $desktop_up |"
        [ "$FS" = nxfs ] && echo "| NXFS volume afterwards | $(summary_get "$s" volume) |"
        echo "| User-process faults (several are on purpose) | $(summary_get "$s" user_faults) |"
        echo
        echo "| Test | Result | Seconds |"
        echo "|---|---|---|"
        grep -E '^run_[A-Za-z0-9_.-]+=' "$s" | grep -v '_s=\|_lines=' | while IFS='=' read -r k v; do
            n="${k#run_}"
            echo "| $n | $v | $(summary_get "$s" "run_${n}_s") |"
        done
        echo
        echo "Checks skipped inside passing tests:"
        echo
        skips=$(tr -d '\r' < "$serial" | grep -aoE '^\[[A-Z0-9_]+\] SKIP .*' | sort -u | sed 's/^/- /')
        echo "${skips:-- none}"
        echo
        echo "Other VMs running when this one started: $(summary_get "$s" other_vms_at_start)."
        echo
    } >> "$REPORT"
done

# ---- 4. Note text stays out of the serial log ----
if scripts/qemu_notes_log_test.sh --wait-vm "$WAIT_VM" --image "$IMAGE" --out "$OUT/notes-log" > "$OUT/notes-log.log" 2>&1; then notes=PASS; else notes=FAIL; STATUS=1; fi
log "note text not in the serial log: $notes"
{
    echo "## Note text stays out of the serial log: $notes"
    echo
    grep -a ' FAIL ' "$OUT/notes-log.log" | sed 's/^/- /'
    echo
} >> "$REPORT"

# ---- 6. The browser is an app; the boot menu works ----
if scripts/qemu_browser_app_test.py --image "$IMAGE" --out "$OUT/browser-app" > "$OUT/browser-app.log" 2>&1; then browser=PASS; else browser=FAIL; STATUS=1; fi
log "browser app and boot menu: $browser"
{
    echo "## The browser is an app, and the boot menu works: $browser"
    echo
    grep -a ' FAIL ' "$OUT/browser-app.log" | sed 's/^/- /'
    echo
} >> "$REPORT"

# ---- 7. NeolyxOS Rescue ----
if scripts/qemu_rescue_test.py --image "$IMAGE" --out "$OUT/rescue" > "$OUT/rescue.log" 2>&1; then rescue=PASS; else rescue=FAIL; STATUS=1; fi
log "NeolyxOS Rescue: $rescue"
{
    echo "## NeolyxOS Rescue: $rescue"
    echo
    grep -a ' FAIL ' "$OUT/rescue.log" | sed 's/^/- /'
    echo
} >> "$REPORT"

# ---- 8. Boot menu without a password ----
if scripts/qemu_boot_menu_test.py --image "$IMAGE" --out "$OUT/boot-menu" > "$OUT/boot-menu.log" 2>&1; then bmenu=PASS; else bmenu=FAIL; STATUS=1; fi
log "boot menu without a password: $bmenu"
{
    echo "## Boot menu without a password: $bmenu"
    echo
    grep -a ' FAIL ' "$OUT/boot-menu.log" | sed 's/^/- /'
    echo
} >> "$REPORT"

# ---- 9. Erase and Start Over ----
if scripts/qemu_erase_test.py --image "$IMAGE" --out "$OUT/erase" > "$OUT/erase.log" 2>&1; then erase=PASS; else erase=FAIL; STATUS=1; fi
log "Erase and Start Over: $erase"
{
    echo "## Erase and Start Over: $erase"
    echo
    grep -a ' FAIL ' "$OUT/erase.log" | sed 's/^/- /'
    echo
} >> "$REPORT"

# ---- 10. Installing on another disk ----
if scripts/qemu_install_test.py --out "$OUT/install" > "$OUT/install.log" 2>&1; then inst=PASS; else inst=FAIL; STATUS=1; fi
log "Installing on another disk: $inst"
{
    echo "## Installing on another disk: $inst"
    echo
    grep -a ' FAIL ' "$OUT/install.log" | sed 's/^/- /'
    echo
} >> "$REPORT"

# ---- 5. Settings as its own process ----
if scripts/qemu_settings_test.sh --wait-vm "$WAIT_VM" --image "$IMAGE" --out "$OUT/settings" > "$OUT/settings.log" 2>&1; then sett=PASS; else sett=FAIL; STATUS=1; fi
log "Settings as its own process: $sett"
{
    echo "## Settings as its own process: $sett"
    echo
    grep -a ' FAIL ' "$OUT/settings.log" | sed 's/^/- /'
    echo
} >> "$REPORT"

{
    echo "Overall: $([ $STATUS -eq 0 ] && echo PASS || echo FAIL)."
    echo
    echo "Logs: \`$OUT\` (serial logs in vm-*/serial.log)."
} >> "$REPORT"
log "report: $REPORT"
exit $STATUS
