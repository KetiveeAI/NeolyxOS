/*
 * NeolyxOS personaltest - what an ordinary program can do with personal files
 *
 * Tries to list, read, write, create, rename and delete under /Users, and to
 * use /tmp, and prints one line for each: "[PERSONAL] <what>: yes" or "no".
 * It judges nothing itself: scripts/qemu_boot_menu_test.py runs it after a
 * normal start (all yes) and in NeolyxOS Rescue, in the browser's place
 * (/Users all no, /tmp yes), on a disk with /Users/ana/notes/secret.txt and
 * /System/Security/probe.txt (never readable).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include <nx/sys.h>

#define DIR_   "/Users/ana/notes"
#define SECRET DIR_ "/secret.txt"

static void say(const char *what, int ok) {
    printf("[PERSONAL] %s: %s\n", what, ok ? "yes" : "no");
}

static int can_list(const char *path) {
    static nxsys_dirent_t e[8];
    uint32_t n = 0;
    return nxsys_readdir(path, e, 8, &n) >= 0 && n > 0;
}

static int can_read(const char *path) {
    char buf[32] = "";
    long fd = nxsys_open(path, NXSYS_O_RDONLY, 0);
    if (fd < 0) return 0;
    long n = nxsys_read((int)fd, buf, sizeof(buf) - 1);
    (void)nxsys_close((int)fd);
    return n > 0;
}

static int can_create(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) return 0;
    int ok = fputs("made by personaltest\n", f) >= 0;
    return fclose(f) == 0 && ok;
}

int main(void) {
    say("list /Users", can_list("/Users"));
    say("list a home folder", can_list("/Users/ana"));
    say("read a file", can_read(SECRET));
    say("read it in other letters", can_read("/tmp/../users/ANA/notes/secret.txt"));
    say("read it through another folder", can_read("/tmp/../Users/ana/notes/secret.txt"));
    say("create a file", can_create(DIR_ "/new.txt"));
    say("make a folder", nxsys_mkdir(DIR_ "/folder", 0755) >= 0);
    say("rename a file", nxsys_rename(DIR_ "/other.txt", DIR_ "/moved.txt") >= 0);
    say("delete a file", nxsys_unlink(DIR_ "/gone.txt") >= 0);
    say("read beside the account store", can_read("/System/Security/probe.txt"));
    say("use the temporary folder", can_create("/tmp/personal.txt") && can_read("/tmp/personal.txt"));
    printf("[PERSONAL] done\n");
    return 0;
}
