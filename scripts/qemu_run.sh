#!/bin/bash
#
# NeolyxOS - boot an image headless in QEMU, wait for the desktop, optionally
# launch test programs from the app drawer, and write a summary.
#
# Used by CI (boot smoke job), by scripts/regression.sh and by hand. It never
# changes the image it is given: it boots a private copy with the Setup
# marker added, so a test run starts on the desktop, not in Setup.
#
# Usage: scripts/qemu_run.sh [options]
#   --image FILE        image to boot (default: neolyx.img)
#   --cpus N            virtual CPUs (default: 2)
#   --mem SIZE          memory, QEMU syntax such as 1G or 4G (default: 4G)
#   --machine TYPE      QEMU machine: pc (default) or q35. q35 puts about 2 GB
#                       of RAM below 4 GB, pc about 3 GB; the rest is above
#   --low-ram SIZE      put at most SIZE of the memory below 4 GB and the rest
#                       above, so a 2 GB guest can test RAM above 4 GB
#                       (QEMU max-ram-below-4g), such as --mem 2G --low-ram 1G
#   --boot-timeout SEC  seconds to wait for the desktop (default: 360)
#   --run NAME[:SEC[:TEXT]]
#                       after the desktop is ready, launch /apps/NAME from the
#                       app drawer and wait up to SEC seconds (default 180)
#                       for "RESULT: PASS" (or for TEXT, a fixed string, when
#                       given: for tests whose last part needs a person).
#                       "RESULT: FAIL", "] FAIL", ": FAIL" or "(FAIL)" in
#                       its output fails the run.
#                       Repeat the option to run several programs in order.
#   --input NAME:READY:CMDS
#                       after /apps/NAME is launched by --run, wait for the
#                       fixed string READY in its output, then send CMDS to
#                       the QEMU monitor: commands separated by ';', each one
#                       of "sendkey KEY", "mouse_move DX DY" or
#                       "mouse_button N" (0.4 s apart). Keys go to the
#                       focused window, the pointer starts at the screen
#                       centre. For tests that need keyboard and mouse input.
#   --idle SEC          after boot, before any --run, stay idle SEC seconds
#                       and record the host CPU QEMU used in that time
#                       (idle_host_cpu_pct, % of all virtual CPUs)
#   --screenshot        save a PPM screendump of the final screen (the VGA
#                       head); with --virtio-gpu also screen-virtio.ppm,
#                       the virtio-gpu head
#   --out DIR           output folder (default: build/qemu-run)
#   --wait-vm SEC       first wait up to SEC seconds (default 900) until no other
#                       QEMU runs on this machine: a second VM distorts every
#                       timing and has run the build machine out of memory.
#                       After that the run goes on and says so; 0 = no waiting
#   --no-net            boot without a network card
#   --virtio-gpu        add a virtio-gpu-pci device next to the default VGA
#                       (the VGA stays the boot display)
#   --flag NAME         write \EFI\BOOT\NAME into the image copy, for the
#                       loader's switches (NAME ends in .flg, e.g.
#                       novirtiogpu.flg). Repeatable.
#   --port N            AHCI port (0..5) of the boot disk (default: 0)
#   --disk N:FILE       attach a private copy of FILE as one more disk on AHCI
#                       port N. The firmware still starts from the boot disk.
#                       Repeatable.
#   --keep-disks        afterwards leave the disks as the guest left them in
#                       --out: boot.img and disk-N.img
#
# An image with a partition table (scripts/make_gpt_image.sh) boots too. The
# Setup marker is then not added here: make the image with --setup-done.
#
# Output in --out: serial.log, summary.txt (key=value lines), screen.ppm
# (and screen-virtio.ppm with --virtio-gpu --screenshot).
# summary.txt records the serial.log line range of every phase
# (idle_lines, run_NAME_lines = first-last) so callers can read the
# desktop's "[DESKTOP] Frames:" lines for each phase.
# Exit status: 0 when the desktop came up, the kernel did not halt, the
# desktop process did not exit and every --run program passed; 1 otherwise;
# 2 on bad usage. Faults in ordinary user processes are counted, not failed:
# several tests crash a child on purpose.
#
# Needs: qemu-system-x86_64, OVMF (/usr/share/ovmf/OVMF.fd or
# /usr/share/OVMF/OVMF_CODE.fd), mtools, nc (OpenBSD netcat, for -U).
#
# Copyright (c) 2025 KetiveeAI

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="$ROOT/neolyx.img"
CPUS=2
MEM=4G
MACHINE=pc
LOW_RAM=""
BOOT_TIMEOUT=360
OUT="$ROOT/build/qemu-run"
IDLE=0
WAIT_VM=900
SHOT=0
NET=1
VGPU=0
RUNS=()
FLAGS=()
INPUTS=()
PORT=0
DISKS=()
KEEP=0

READY_LINE='[DESKTOP] Initial render complete'
EXIT_WAIT=30   # seconds to wait for a --run program to exit after its result

log()  { echo "[QEMU-RUN] $*"; }
fail() { echo "[QEMU-RUN] ERROR: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case "$1" in
        --image)        [ $# -ge 2 ] || fail "--image needs a file"; IMAGE="$2"; shift 2 ;;
        --cpus)         [ $# -ge 2 ] || fail "--cpus needs a number"; CPUS="$2"; shift 2 ;;
        --mem)          [ $# -ge 2 ] || fail "--mem needs a size"; MEM="$2"; shift 2 ;;
        --machine)      [ $# -ge 2 ] || fail "--machine needs a type"; MACHINE="$2"; shift 2 ;;
        --low-ram)      [ $# -ge 2 ] || fail "--low-ram needs a size"; LOW_RAM="$2"; shift 2 ;;
        --boot-timeout) [ $# -ge 2 ] || fail "--boot-timeout needs seconds"; BOOT_TIMEOUT="$2"; shift 2 ;;
        --run)          [ $# -ge 2 ] || fail "--run needs a program name"; RUNS+=("$2"); shift 2 ;;
        --idle)         [ $# -ge 2 ] || fail "--idle needs seconds"; IDLE="$2"; shift 2 ;;
        --input)        [ $# -ge 2 ] || fail "--input needs NAME:READY:CMDS"; INPUTS+=("$2"); shift 2 ;;
        --wait-vm)      [ $# -ge 2 ] || fail "--wait-vm needs seconds"; WAIT_VM="$2"; shift 2 ;;
        --screenshot)   SHOT=1; shift ;;
        --out)          [ $# -ge 2 ] || fail "--out needs a folder"; OUT="$2"; shift 2 ;;
        --no-net)       NET=0; shift ;;
        --virtio-gpu)   VGPU=1; shift ;;
        --flag)         [ $# -ge 2 ] || fail "--flag needs a file name"; FLAGS+=("$2"); shift 2 ;;
        --port)         [ $# -ge 2 ] || fail "--port needs a number"; PORT="$2"; shift 2 ;;
        --disk)         [ $# -ge 2 ] || fail "--disk needs PORT:FILE"; DISKS+=("$2"); shift 2 ;;
        --keep-disks)   KEEP=1; shift ;;
        -h|--help)      sed -n '2,/^# Copyright/p' "$0"; exit 0 ;;
        *)              fail "unknown option: $1 (see --help)" ;;
    esac
done

# ---- Validate input ----
is_uint() { case "$1" in ''|*[!0-9]*) return 1 ;; *) return 0 ;; esac; }
is_uint "$CPUS" && [ "$CPUS" -ge 1 ] && [ "$CPUS" -le 16 ] || fail "--cpus must be 1..16"
is_uint "$BOOT_TIMEOUT" && [ "$BOOT_TIMEOUT" -ge 10 ] || fail "--boot-timeout must be >= 10"
is_uint "$IDLE" || fail "--idle must be a whole number of seconds"
is_uint "$WAIT_VM" || fail "--wait-vm must be a whole number of seconds"
case "$MACHINE" in pc|q35) ;; *) fail "--machine must be pc or q35" ;; esac
case "$MEM" in *[!0-9MG]*|'') fail "--mem must look like 1024M or 4G" ;; esac
case "$LOW_RAM" in *[!0-9MG]*) fail "--low-ram must look like 1024M or 1G" ;; esac
[ -f "$IMAGE" ] || fail "image not found: $IMAGE (run ./build_all.sh and ./rebuild_image.sh)"
case "$PORT" in [0-5]) ;; *) fail "--port must be 0..5" ;; esac
used_ports=" $PORT "
for d in "${DISKS[@]}"; do
    case "$d" in [0-5]:?*) ;; *) fail "--disk must be PORT:FILE with a port 0..5: '$d'" ;; esac
    case "$used_ports" in *" ${d%%:*} "*) fail "AHCI port ${d%%:*} is used twice" ;; esac
    used_ports+="${d%%:*} "
    [ -f "${d#*:}" ] || fail "image not found: ${d#*:}"
done
for r in "${RUNS[@]}"; do
    name="${r%%:*}"
    case "$name" in ''|*[!A-Za-z0-9_.-]*|.*) fail "bad program name in --run: '$name'" ;; esac
    if [ "$r" != "$name" ]; then
        rest="${r#*:}"
        is_uint "${rest%%:*}" || fail "bad timeout in --run $r"
    fi
done
for f in "${FLAGS[@]}"; do
    case "$f" in *[!a-z0-9_.]*|.*|*..*) fail "bad --flag name: '$f'" ;; esac
    case "$f" in *.flg) ;; *) fail "--flag name must end in .flg: '$f'" ;; esac
done
# --input: NAME:READY:CMDS, with only harmless monitor commands
for spec in "${INPUTS[@]}"; do
    in_name="${spec%%:*}"
    rest="${spec#*:}"
    [ "$rest" != "$spec" ] && [ "${rest#*:}" != "$rest" ] || fail "--input must be NAME:READY:CMDS: '$spec'"
    case "$in_name" in ''|*[!A-Za-z0-9_.-]*|.*) fail "bad program name in --input: '$in_name'" ;; esac
    in_cmds="${rest#*:}"
    IFS=';' read -r -a in_list <<< "$in_cmds"
    for c in "${in_list[@]}"; do
        case "$c" in
            "sendkey "*|"mouse_move "*|"mouse_button "*) ;;
            *) fail "--input command not allowed: '$c' (sendkey, mouse_move, mouse_button only)" ;;
        esac
        case "$c" in *[!A-Za-z0-9_\ -]*) fail "bad characters in --input command: '$c'" ;; esac
    done
done

for tool in qemu-system-x86_64 mcopy mmd mdir nc; do
    command -v "$tool" >/dev/null 2>&1 || fail "'$tool' not found"
done
OVMF=""
for f in /usr/share/ovmf/OVMF.fd /usr/share/OVMF/OVMF.fd /usr/share/qemu/OVMF.fd; do
    [ -f "$f" ] && { OVMF="$f"; break; }
done
[ -n "$OVMF" ] || fail "OVMF firmware not found (install the ovmf package)"

mkdir -p "$OUT" || fail "cannot create $OUT"
SERIAL="$OUT/serial.log"
SUMMARY="$OUT/summary.txt"
WORK="$(mktemp -d)"
# A socket path must be shorter than 108 bytes, so not below TMPDIR
SOCKDIR="$(mktemp -d /tmp/nxmon.XXXXXX)" || fail "cannot create a folder for the monitor socket"
MON="$SOCKDIR/monitor.sock"
QEMU_PID=""

cleanup() {
    if [ -n "$QEMU_PID" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
        kill "$QEMU_PID" 2>/dev/null
        sleep 1
        kill -9 "$QEMU_PID" 2>/dev/null
    fi
    if [ "$KEEP" -eq 1 ]; then
        for f in "$WORK"/*.img; do [ -f "$f" ] && mv "$f" "$OUT/"; done
    fi
    rm -rf "$WORK" "$SOCKDIR"
}
trap cleanup EXIT

: > "$SERIAL"
: > "$SUMMARY"
summary() { echo "$1=$2" >> "$SUMMARY"; }

# ---- Private copy of the image, with the Setup marker ----
cp "$IMAGE" "$WORK/boot.img" || fail "cannot copy $IMAGE"
# The FAT volume with \EFI: the whole image, or the partition at sector 2048
FAT="$WORK/boot.img"
NXFS=0
if [ "$(dd if="$IMAGE" bs=1 skip=512 count=8 status=none | tr -d '\0')" = "EFI PART" ]; then
    FAT="$WORK/boot.img@@1048576"
    mdir -i "$FAT" ::/EFI/BOOT >/dev/null 2>&1 || fail "$IMAGE has no EFI partition at sector 2048"
    marker='# NeolyxOS first-run setup marker (written by scripts/qemu_run.sh)\n[setup]\n'
    if make -s -C "$ROOT/tools/nxfs" >&2 && "$ROOT/tools/nxfs/build/nxfs" where "$WORK/boot.img" >/dev/null 2>&1; then
        printf "$marker" | "$ROOT/tools/nxfs/build/nxfs" put "$WORK/boot.img" - /System/Config/setup_complete.nlc >/dev/null \
            || fail "cannot write the Setup marker into the NXFS partition of the image copy"
        NXFS=1
    else    # FAT32, behind the 512 MiB EFI partition
        printf "$marker" | mcopy -o -i "$WORK/boot.img@@$((1050624 * 512))" - ::/System/Config/setup_complete.nlc \
            || fail "cannot write the Setup marker into the system partition of the image copy"
    fi
else
    mdir -i "$FAT" ::/System >/dev/null 2>&1 || mmd -i "$FAT" ::/System
    mdir -i "$FAT" ::/System/Config >/dev/null 2>&1 || mmd -i "$FAT" ::/System/Config
    printf '# NeolyxOS first-run setup marker (written by scripts/qemu_run.sh)\n[setup]\n' \
        | mcopy -o -i "$FAT" - ::/System/Config/setup_complete.nlc \
        || fail "cannot write the Setup marker into the image copy"
fi
for f in "${FLAGS[@]}"; do
    printf 'written by scripts/qemu_run.sh\n' | mcopy -o -i "$FAT" - "::/EFI/BOOT/$f" \
        || fail "cannot write \\EFI\\BOOT\\$f into the image copy"
    log "flag file \\EFI\\BOOT\\$f added"
done
DISK_ARGS=()
for d in "${DISKS[@]}"; do
    n="${d%%:*}"
    cp "${d#*:}" "$WORK/disk-$n.img" || fail "cannot copy ${d#*:}"
    DISK_ARGS+=(-drive "file=$WORK/disk-$n.img,format=raw,if=none,id=disk$n" -device "ide-hd,drive=disk$n,bus=ahci0.$n")
done

# ---- Boot ----
ACCEL=(-accel tcg)
ACCEL_NAME=tcg
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    ACCEL=(-enable-kvm -cpu host)
    ACCEL_NAME=kvm
fi
NET_ARGS=()
[ "$NET" -eq 1 ] && NET_ARGS=(-netdev user,id=net0 -device e1000,netdev=net0)
GPU_ARGS=()
[ "$VGPU" -eq 1 ] && GPU_ARGS=(-device virtio-gpu-pci,id=vgpu0)

log "booting $(basename "$IMAGE"): ${MACHINE}, ${CPUS} CPU, ${MEM} RAM, accel ${ACCEL_NAME}"
summary accel "$ACCEL_NAME"
summary cpus "$CPUS"
summary mem "$MEM"
summary machine "$MACHINE"
[ -n "$LOW_RAM" ] && summary low_ram "$LOW_RAM"
summary virtio_gpu "$VGPU"
summary flags "\"${FLAGS[*]:-}\""
summary port "$PORT"
summary disks "\"${DISKS[*]:-}\""

# One VM at a time. The process name is cut to 15 characters by the kernel.
other_vms() { pgrep -c -x qemu-system-x86; }
waited=0
[ "$(other_vms)" -gt 0 ] && [ "$WAIT_VM" -gt 0 ] && log "another QEMU is running; waiting up to ${WAIT_VM} s"
while [ "$(other_vms)" -gt 0 ] && [ "$waited" -lt "$WAIT_VM" ]; do sleep 1; waited=$((waited + 1)); done
OTHER_VMS=$(other_vms)
summary waited_for_vm_s "$waited"
summary other_vms_at_start "$OTHER_VMS"
[ "$OTHER_VMS" -gt 0 ] && log "WARNING: $OTHER_VMS other QEMU running; timings are not reliable"

START_NS=$(date +%s%N)
qemu-system-x86_64 "${ACCEL[@]}" -bios "$OVMF" \
    -machine "$MACHINE,usb=off${LOW_RAM:+,max-ram-below-4g=$LOW_RAM}" \
    -device ahci,id=ahci0 \
    -drive file="$WORK/boot.img",format=raw,if=none,id=boot \
    -device "ide-hd,drive=boot,bus=ahci0.$PORT,bootindex=1" \
    "${DISK_ARGS[@]}" \
    -m "$MEM" -smp "$CPUS" \
    "${NET_ARGS[@]}" \
    "${GPU_ARGS[@]}" \
    -display none -serial file:"$SERIAL" \
    -monitor unix:"$MON",server,nowait \
    -no-reboot &
QEMU_PID=$!

elapsed_s() { echo $(( ($(date +%s%N) - START_NS) / 1000000000 )); }

mon() {
    # One monitor command; nc -N closes after stdin ends.
    printf '%s\n' "$1" | nc -U -N "$MON" >/dev/null 2>&1
}
key() { mon "sendkey $1"; sleep 0.4; }

# The kernel halted, or the desktop is gone: the system is down.
FATAL_RE="KERNEL EXCEPTION|KERNEL PANIC|Process [0-9]+ \\('desktop'\\) exited"
fatal() {
    grep -aqE "$FATAL_RE" "$SERIAL"
}

alive() { kill -0 "$QEMU_PID" 2>/dev/null; }

# ---- Wait for the desktop ----
READY=0
while [ "$(elapsed_s)" -lt "$BOOT_TIMEOUT" ]; do
    alive || break
    if grep -qF "$READY_LINE" "$SERIAL"; then READY=1; break; fi
    fatal && break
    sleep 1
done
BOOT_S=$(elapsed_s)
STATUS=0
STOPPED=0
if [ "$READY" -eq 1 ]; then
    log "desktop ready after ${BOOT_S} s"
    summary boot_ready_s "$BOOT_S"
else
    log "desktop NOT ready after ${BOOT_S} s"
    summary boot_ready_s none
    STATUS=1
fi
summary abi_line "\"$(grep -m1 '^\[SYSCALL\] NeolyxOS ABI' "$SERIAL" | tr -d '\r"')\""
# The CPU the guest saw (with KVM: the host's). Some faults depend on the vendor.
summary guest_cpu "\"$(grep -a -m1 '^\[NXSysInfo\] CPU:' "$SERIAL" | sed 's/^\[NXSysInfo\] CPU: *//' | tr -d '\r"' | tr -s ' ' | sed 's/ $//')\""

# ---- Idle measurement (before any program runs) ----
# Host CPU time of the QEMU process (utime + stime, in clock ticks) over
# the idle window, as a share of all virtual CPUs.
qemu_cpu_ticks() {
    awk '{ print $14 + $15 }' "/proc/$QEMU_PID/stat" 2>/dev/null
}
if [ "$IDLE" -gt 0 ] && [ "$READY" -eq 1 ] && alive; then
    log "idle for ${IDLE} s"
    sleep 3
    l0=$(wc -l < "$SERIAL")
    c0=$(qemu_cpu_ticks)
    t0=$(date +%s%N)
    sleep "$IDLE"
    c1=$(qemu_cpu_ticks)
    t1=$(date +%s%N)
    l1=$(wc -l < "$SERIAL")
    hz=$(getconf CLK_TCK)
    if [ -n "$c0" ] && [ -n "$c1" ]; then
        pct=$(awk -v c="$((c1 - c0))" -v hz="$hz" -v ns="$((t1 - t0))" -v n="$CPUS" \
              'BEGIN { printf "%.1f", 100 * (c / hz) / (ns / 1e9) / n }')
        summary idle_host_cpu_pct "$pct"
        log "idle: QEMU used ${pct}% of ${CPUS} virtual CPU(s) on the host"
    fi
    summary idle_s "$IDLE"
    summary idle_lines "$((l0 + 1))-$l1"
fi

# ---- Launch programs from the app drawer ----
# The drawer lists /apps programs first, in directory order (one
# "[DRAWER] Found program /apps/NAME" line each). Its selection is kept
# between openings and starts at -1, so: Right once (-1 -> 0), Left enough
# times to reach 0, then Right to the program's index, then Enter.
drawer_index() {
    grep -a '^\[DRAWER\] Found program /apps/' "$SERIAL" | tr -d '\r' \
        | awk -v want="/apps/$1" '{ if ($4 == want) { print NR - 1; exit } }'
}

launch() {
    local name="$1" idx count i tries before
    idx=$(drawer_index "$name")
    [ -n "$idx" ] || { log "/apps/$name is not in the app drawer"; return 1; }
    count=$(grep -ac '^\[DRAWER\] Found program /apps/' "$SERIAL")
    for tries in 1 2 3; do
        # Test programs start from the drawer ("[DRAWER] Launching");
        # built-in apps installed as programs start through the shell
        # ("[DESKTOP] Starting"), which focuses an open window instead.
        before=$(grep -acE "^\[(DRAWER\] Launching|DESKTOP\] Starting) /apps/" "$SERIAL")
        key meta_l
        sleep 4
        key right
        for ((i = 0; i < count + 2; i++)); do key left; done
        for ((i = 0; i < idx; i++)); do key right; done
        key ret
        sleep 3
        local last
        last=$(grep -aE "^\[(DRAWER\] Launching|DESKTOP\] Starting) /apps/" "$SERIAL" | tail -n +$((before + 1)) | tail -1 | tr -d '\r')
        if [ "$last" = "[DRAWER] Launching /apps/$name" ] || [ "$last" = "[DESKTOP] Starting /apps/$name" ]; then return 0; fi
        log "launch attempt $tries for $name did not start it (${last:-nothing launched}); retrying"
        key esc
        sleep 2
    done
    return 1
}

for r in "${RUNS[@]}"; do
    [ "$READY" -eq 1 ] || break
    alive || { STATUS=1; break; }
    name="${r%%:*}"
    limit=180
    want='RESULT: PASS'
    if [ "$r" != "$name" ]; then
        rest="${r#*:}"
        limit="${rest%%:*}"
        [ "$rest" != "$limit" ] && want="${rest#*:}"
    fi
    lines_before=$(wc -l < "$SERIAL")
    if ! launch "$name"; then
        summary "run_$name" not_launched
        STATUS=1
        continue
    fi
    t0=$(date +%s)
    for spec in "${INPUTS[@]}"; do
        [ "${spec%%:*}" = "$name" ] || continue
        rest="${spec#*:}"
        ready="${rest%%:*}"
        in_cmds="${rest#*:}"
        sent=0
        while [ $(( $(date +%s) - t0 )) -lt "$limit" ]; do
            if tail -n +"$((lines_before + 1))" "$SERIAL" | tr -d '\r' | grep -qF -- "$ready"; then
                sleep 1
                IFS=';' read -r -a in_list <<< "$in_cmds"
                for c in "${in_list[@]}"; do mon "$c"; sleep 0.4; done
                log "$name: sent ${#in_list[@]} input command(s) after \"$ready\""
                sent=1
                break
            fi
            alive || break
            fatal && break
            sleep 1
        done
        [ "$sent" -eq 1 ] || log "$name: \"$ready\" never appeared; no input sent"
    done
    result=timeout
    while [ $(( $(date +%s) - t0 )) -lt "$limit" ]; do
        new=$(tail -n +"$((lines_before + 1))" "$SERIAL" | tr -d '\r')
        if echo "$new" | grep -qE 'RESULT: FAIL|\] FAIL( |$)|\(FAIL\)|: FAIL'; then result=fail; break; fi
        if echo "$new" | grep -qF -- "$want"; then result=pass; break; fi
        alive || { result=qemu_exited; break; }
        fatal && { result=system_down; break; }
        sleep 2
    done
    # Let the program finish before the next one starts, so its last lines
    # (often its RESULT line after a FAIL) are not read as the next
    # program's output. Programs that keep a window open never exit: give
    # up after EXIT_WAIT seconds.
    # The desktop is the parent of the launched program; its own
    # children may share its name.
    t1=$(date +%s)
    desktop_pid=$(tr -d '\r' < "$SERIAL" \
          | sed -n "s/^\[PROC\] Spawned 'desktop' PID \([0-9][0-9]*\) .*/\1/p" | tail -1)
    pid=$(tail -n +"$((lines_before + 1))" "$SERIAL" | tr -d '\r' \
          | sed -n "s/^\[PROC\] Spawned '$name' PID \([0-9][0-9]*\) (parent ${desktop_pid:-1}).*/\1/p" | head -1)
    while [ -n "$pid" ] && [ $(( $(date +%s) - t1 )) -lt "$EXIT_WAIT" ]; do
        tail -n +"$((lines_before + 1))" "$SERIAL" | tr -d '\r' \
            | grep -qE "^\[PROC\] Process $pid \('$name'\) exited" && break
        alive || break
        sleep 1
    done
    log "$name: $result ($(( t1 - t0 )) s)"
    summary "run_${name}_lines" "$((lines_before + 1))-$(wc -l < "$SERIAL")"
    summary "run_$name" "$result"
    summary "run_${name}_s" "$(( t1 - t0 ))"
    [ "$result" = pass ] || STATUS=1
done

if [ "$SHOT" -eq 1 ] && alive; then
    mon "screendump $WORK/screen.ppm"
    [ "$VGPU" -eq 1 ] && mon "screendump $WORK/screen-virtio.ppm vgpu0"
    sleep 2
    [ -s "$WORK/screen.ppm" ] && cp "$WORK/screen.ppm" "$OUT/screen.ppm" && log "screenshot: $OUT/screen.ppm"
    if [ "$VGPU" -eq 1 ] && [ -s "$WORK/screen-virtio.ppm" ]; then
        cp "$WORK/screen-virtio.ppm" "$OUT/screen-virtio.ppm" && log "screenshot (virtio-gpu head): $OUT/screen-virtio.ppm"
    elif [ "$VGPU" -eq 1 ]; then
        log "WARNING: no screendump of the virtio-gpu head (QEMU refused 'screendump ... vgpu0')"
    fi
fi

# An NXFS volume (scripts/make_gpt_image.sh) must be whole after a run. The
# VM is stopped first, as by a power cut: lost space is reported, not failed.
if [ "$NXFS" -eq 1 ]; then
    if alive; then kill -9 "$QEMU_PID"; wait "$QEMU_PID" 2>/dev/null; fi
    "$ROOT/tools/nxfs/build/nxfs" check "$WORK/boot.img" > "$OUT/volume.txt" 2>&1
    rc=$?
    volume="$(grep -m1 '^RESULT: ' "$OUT/volume.txt" | cut -c9-)"
    summary volume "\"${volume:-cannot be checked}\""
    log "NXFS volume: ${volume:-cannot be checked, see $OUT/volume.txt}"
    [ "$rc" -eq 0 ] || [ "$rc" -eq 3 ] || STATUS=1
    STOPPED=1
fi

summary user_faults "$(grep -ac '^\[FAULT\] Vector' "$SERIAL")"
if fatal; then
    log "the system went down:"
    grep -aE -m3 -B2 -A70 "$FATAL_RE" "$SERIAL" | sed 's/^/    /'
    summary system_down yes
    STATUS=1
else
    summary system_down no
fi
[ "$STOPPED" -eq 1 ] || alive || { log "QEMU exited early"; summary qemu_exited_early yes; }

summary status "$([ "$STATUS" -eq 0 ] && echo pass || echo fail)"
log "summary: $SUMMARY"
exit "$STATUS"
