# NeolyxOS - keep the desktop with the crash keys off images people get.
#
# Source this and call: refuse_test_desktop FILE
# Returns 1 with a message when FILE was built with -DDESKTOP_CRASH_TEST
# (scripts/qemu_desktop_crash_test.py), unless DESKTOP_CRASH_TEST=1 is set.

refuse_test_desktop() {
    grep -aqF '[CRASHTEST]' "$1" || return 0
    if [ "${DESKTOP_CRASH_TEST:-0}" = 1 ]; then
        echo "WARNING: $1 is a TEST build: F9, F10 and F11 crash it. Never publish this image."
        return 0
    fi
    echo "ERROR: $1 was built with DESKTOP_CRASH_TEST: F9, F10 and F11 crash it." >&2
    echo "       Run './build_all.sh clean' for a normal build, or set DESKTOP_CRASH_TEST=1 for a test image." >&2
    return 1
}
