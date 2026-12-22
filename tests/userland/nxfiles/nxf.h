/*
 * NeolyxOS file commands (ls cat cp mv rm mkdir rmdir)
 *
 * Rules all of them follow:
 *   - nothing is replaced unless -f is given, and never a folder;
 *   - a file gets its final name only when it is complete and on the disk:
 *     copies are written as "nxcp-<pid>-<n>.partial" next to the target;
 *   - a replaced file is set aside first and put back if the new one cannot
 *     take its place (the kernel's rename never replaces a file);
 *   - a folder is deleted with its contents only by rm -r, and never the
 *     folder you are in, one above it, or "/". The kernel's System
 *     Integrity Protection guards system paths on top of this;
 *   - names read from a disk are untrusted: control characters are shown
 *     as "?" and a name with "/" in it is refused.
 *
 * Exit status: 0 all done, 1 something failed (each failure is reported on
 * fd 2), 2 wrong usage.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXF_H
#define NEOLYX_NXF_H

#include <stddef.h>
#include <stdint.h>
#include <nx/sys.h>

#define NXF_PATH_MAX   NXSYS_PATH_MAX   /* 256, with the NUL */
#define NXF_LIST_MAX   4096u            /* entries readdir (30) returns at most */
#define NXF_RM_STEPS   1000000u         /* items one rm -r may touch */

/* errno values the kernel returns, negated (core/syscall.h) */
#define NXF_ENOENT        2
#define NXF_EINTR         4
#define NXF_EIO           5
#define NXF_EAGAIN        11
#define NXF_ENOMEM        12
#define NXF_EEXIST        17
#define NXF_EISDIR        21
#define NXF_EINVAL        22
#define NXF_EPIPE         32
#define NXF_ENAMETOOLONG  36
#define NXF_ENOSYS        38

/* Refusals of these programs, outside the kernel's errno range */
#define NXF_E_SAME        1001   /* source and target are one file */
#define NXF_E_EXISTS      1002   /* target exists and -f was not given */
#define NXF_E_CHANGED     1003   /* the source got shorter while it was copied */
#define NXF_E_CHECK       1004   /* the written copy has the wrong size */
#define NXF_E_NAME        1005   /* a name on the disk is not usable */
#define NXF_E_INUSE_CWD   1006   /* the current folder, one above it, or "/" */
#define NXF_E_TOO_MANY    1007   /* rm -r step limit */
#define NXF_E_NOT_FILE    1008   /* not a regular file */
#define NXF_E_SET_ASIDE   1009   /* the old file could not be put back */
#define NXF_E_OLD_LEFT    1010   /* done, but the replaced file is still there */

/* ---- nxf_ops.c ---- */

/** Write all of buf. @return 0 or -errno (a write of 0 bytes is -EIO) */
long nxf_write_all(int fd, const void *buf, size_t n);

/** Read once, retrying when interrupted. @return bytes, 0 at the end, -errno */
long nxf_read(int fd, void *buf, size_t n);

/** Text for a negative result. Never NULL. */
const char *nxf_strerror(long rc);

/** Print "cmd: what: why" on fd 2 with control characters as "?". */
void nxf_error(const char *cmd, const char *what, const char *why);

/**
 * Absolute form of path with ".", ".." and double "/" resolved, as the
 * kernel does it. @return 0, -ENAMETOOLONG, -ENOENT (empty), or getcwd's error
 */
long nxf_abs(const char *path, char out[NXF_PATH_MAX]);

/** 1 when abs (from nxf_abs) is "/", the current folder, or above it. */
int nxf_holds_cwd(const char *abs);

/** out = dir + "/" + name. @return 0 or -ENAMETOOLONG */
long nxf_join(const char *dir, const char *name, char out[NXF_PATH_MAX]);

/** Last component of an absolute path ("" for "/"). */
const char *nxf_base(const char *abs);

/** 1 for a directory, 0 for something else, or -errno. */
long nxf_is_dir(const char *path);

/**
 * Copy the file src to dst (both absolute). dst appears only when the copy
 * is complete, synced and has the right size; on any failure an existing dst
 * is unchanged. @param aside receives the path of the set-aside old file for
 * NXF_E_SET_ASIDE and NXF_E_OLD_LEFT.
 * @return 0, -errno or -NXF_E_*
 */
long nxf_copy(const char *src, const char *dst, int replace, char aside[NXF_PATH_MAX]);

/**
 * Move src to dst (both absolute): a rename on one volume; for a file on
 * another volume a copy, then the original is deleted.
 * @return as nxf_copy. *copied is 1 when dst is complete but src could not
 *         be deleted.
 */
long nxf_move(const char *src, const char *dst, int replace,
              char aside[NXF_PATH_MAX], int *copied);

/**
 * Delete the folder abs and everything in it. Stops at the first failure
 * and leaves its path in at.
 */
long nxf_remove_tree(const char *abs, char at[NXF_PATH_MAX]);

/** Delete a file (unlink, 27). */
long nxf_unlink(const char *path);

/* ---- nxf_cmds.c ---- */

int nxf_ls(int argc, char **argv);
int nxf_cat(int argc, char **argv);
int nxf_cp(int argc, char **argv);
int nxf_mv(int argc, char **argv);
int nxf_rm(int argc, char **argv);
int nxf_mkdir(int argc, char **argv);
int nxf_rmdir(int argc, char **argv);

#endif /* NEOLYX_NXF_H */
