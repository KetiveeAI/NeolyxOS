/*
 * NeolyxOS - paths in logs, without personal file names
 *
 * A file name can be user text: Notes names a file after the first line of
 * the note. Log lines are kept and shared (serial log, saved kernel log),
 * so every log line with a path goes through log_path_format():
 *
 *   /System/Config/desktop.nlc            shown as it is (system folders)
 *   /Users/ana/Documents/Notes/Flu.txt    /Users/ana/Documents/Notes/<name:7>
 *   /Users/ana/Ward 3/Flu.txt             /Users/ana/<name:6>/<name:7>
 *
 * N in <name:N> is the length in bytes. The rule is an allowlist: only
 * system folders, the account folder and folder names the system itself
 * creates are shown. Anything else, also on other volumes, is hidden.
 *
 * Header only, no dependencies: used by the kernel (through fs/fs_log.h),
 * by the desktop and its apps, and by tests/host/log_path_test.c.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_FS_LOG_PATH_H
#define NEOLYX_FS_LOG_PATH_H

/* Buffer size that fits any system path the SIP rules accept */
#define LOG_PATH_MAX 512

/* Is the component s[0..n) equal to the word w? Case-insensitive (FAT). */
static inline int log_path_is(const char *s, int n, const char *w) {
    int i = 0;
    for (; i < n && w[i]; i++) {
        char a = s[i], b = w[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
    }
    return i == n && w[i] == '\0';
}

static inline int log_path_in(const char *s, int n, const char *const *words) {
    for (; *words; words++) if (log_path_is(s, n, *words)) return 1;
    return 0;
}

/* Append one character; returns the new length (never past cap - 1). */
static inline int log_path_putc(char *out, int o, int cap, char c) {
    if (o < cap - 1) out[o++] = c;
    return o;
}

/* Append "<name:N>". */
static inline int log_path_hide(char *out, int o, int cap, int n) {
    char num[12];
    int k = 0;
    for (const char *s = "<name:"; *s; s++) o = log_path_putc(out, o, cap, *s);
    do { num[k++] = (char)('0' + n % 10); n /= 10; } while (n && k < 11);
    while (k) o = log_path_putc(out, o, cap, num[--k]);
    return log_path_putc(out, o, cap, '>');
}

/*
 * Write the loggable form of path to out (cap bytes, always terminated when
 * cap > 0). A result that does not fit ends in "...". path may be NULL
 * ("(null)"), a bare name or malformed. Returns out, so it can be used as an argument.
 */
static inline const char *log_path_format(const char *path, char *out, int cap) {
    /* Everything below these is the system's or an installed program's, and
     * SIP keeps ordinary apps from creating files there. */
    static const char *const system_roots[] = {
        "System", "Kernel", "Boot", "EFI", "kernel.bin", "INSTALLED.MRK", "NvVars",
        "ramfs", "apps", "bin", "sbin", "Library", "Applications", 0
    };
    static const char *const user_roots[] = {
        "Users", "home", "tmp", "var", "Volumes", "mnt", "Public", "Developer",
        "Games", "Caches", "CrashReports", 0
    };
    /* Folder names the system creates in user areas */
    static const char *const known[] = {
        "Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos", "Movies",
        "Notes", "Recently Deleted", "Library", "Preferences", "Applications",
        "Shared", "tmp", 0
    };
    int o = 0, depth = 0, show_all = 0, accounts = 0, dots = 0;

    if (!out || cap <= 0) return "";
    out[0] = '\0';
    if (!path) {
        for (const char *s = "(null)"; *s; s++) o = log_path_putc(out, o, cap, *s);
        out[o] = '\0';
        return out;
    }

    /* ".." could lead out of a system folder, so such a path earns no trust */
    for (const char *p = path; *p; ) {
        const char *s = p;
        while (*p && *p != '/') p++;
        if (p - s == 2 && s[0] == '.' && s[1] == '.') dots = 1;
        if (*p) p++;
    }

    const char *p = path;
    if (*p == '/') o = log_path_putc(out, o, cap, '/');
    else depth = 1;                          /* relative: no trusted root */
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != '/') p++;
        int n = (int)(p - s), more = 0;
        for (const char *q = p; *q; q++) if (*q != '/') { more = 1; break; }

        int show;
        if (depth == 0) {
            int system = log_path_in(s, n, system_roots);
            show_all = system && !dots;
            show = system || log_path_in(s, n, user_roots);
            accounts = !dots && (log_path_is(s, n, "Users") || log_path_is(s, n, "home"));
        } else if (depth == 1 && accounts && more) {
            show = 1;                        /* the account's home folder */
        } else {
            show = show_all || log_path_in(s, n, known) ||
                   log_path_is(s, n, ".") || log_path_is(s, n, "..");
        }

        if (o > 0 && out[o - 1] != '/') o = log_path_putc(out, o, cap, '/');
        if (!show) {
            o = log_path_hide(out, o, cap, n);
        } else {
            /* A control character could forge a log line */
            for (int i = 0; i < n; i++)
                o = log_path_putc(out, o, cap, (unsigned char)s[i] < 0x20 || s[i] == 0x7F ? '?' : s[i]);
        }
        depth++;
        if (o >= cap - 1) {                  /* full: mark it as cut */
            for (int i = o - 3; i >= 0 && i < o; i++) out[i] = '.';
            break;
        }
    }
    out[o] = '\0';
    return out;
}

#endif /* NEOLYX_FS_LOG_PATH_H */
