/*
 * NeolyxOS shell (nxsh) - /bin/nxsh
 *
 * The userspace command shell that Terminal runs on a PTY. It reads lines
 * from fd 0, writes to fds 1 and 2, and starts programs with spawn_ex so
 * they share the terminal or a pipe.
 *
 * On a PTY the shell edits its own line (nxsh_edit.c: arrow keys, Home, End,
 * Delete, history): it turns off the kernel's line editing, echo and Ctrl-C
 * (pty.set_mode) while it reads a line and turns them back on before it runs
 * one, so programs always find the terminal as usual. History lives in
 * memory only and is never written to disk.
 *
 *   nxsh              on a terminal: prompt, read a line, run it, repeat;
 *                     otherwise the same without banner or prompt
 *   nxsh -c 'line'    run one line and exit with its status
 *
 * Language: see nxsh_parse.h (words, quotes, $VAR, |, <, >, >>, 2>, 2>&1).
 * Built-ins: cd, pwd, echo, clear, exit, env, export, unset, help. The file
 * commands (ls, cat, cp, mv, rm, mkdir, rmdir) are programs in /bin
 * (tests/userland/nxfiles).
 * Programs: a name with "/" is a path (relative to the working folder);
 * other names are looked up in $PATH (default /bin:/apps).
 * Exit statuses: the program's own; 127 not found; 126 cannot run;
 * 2 syntax error; 130 Ctrl-C; 128+n after a CPU exception (kernel).
 *
 * Needs from the kernel (docs/kernel/proposals/beta-process-abi.md): pipe,
 * spawn_ex, wait_ex and the PTY. On a kernel without spawn_ex the shell
 * still runs built-ins and starts programs with spawn (13), but it says that
 * their output cannot reach the terminal and refuses pipes and redirections
 * for programs.
 *
 * All storage is static and sized at compile time; every input is checked.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <nx/sys.h>

#include "nxsh_parse.h"
#include "nxsh_edit.h"
#include "nxsh_sys.h"

/* ============ Limits ============ */

#define ENV_MAX        64          /* variables */
#define ENV_ENTRY_MAX  512         /* "NAME=value" with the NUL */
#define PATH_MAX_B     NXSYS_PATH_MAX
#define ENOSYS_V       38
#define EINTR_V        4
#define EAGAIN_V       11
#define EPERM_V        1
#define EINVAL_V       22

#define ST_NOT_FOUND   127
#define ST_CANNOT_RUN  126
#define ST_SYNTAX      2
#define ST_INTERRUPT   130

/* ============ State ============ */

static char  g_env[ENV_MAX][ENV_ENTRY_MAX];
static int   g_env_used[ENV_MAX];
static char *g_envp[ENV_MAX + 1];      /* rebuilt before each spawn */

static int   g_status = 0;             /* $? */
static char  g_status_str[8] = "0";
static int   g_have_spawn_ex = -1;     /* -1 unknown, 0 no, 1 yes */
static int   g_have_spawn_fg = 1;      /* cleared when the kernel refuses NXSH_SPAWN_FG */
static int   g_warned_no_tty = 0;
static int   g_std_open[3];            /* fds 0-2 are open in this process */
static int   g_on_pty = 0;             /* fd 0 is a PTY slave */
static int   g_exit_requested = 0;
static int   g_nested = 0;             /* started from another nxsh */
static int   g_can_edit = 0;           /* fd 0 is a PTY and its mode can be changed */
static uint32_t g_run_mode = 0;        /* PTY mode while programs run */
static nxsh_hist_t g_hist;
static nxsh_edit_t g_edit;

/* Tells a shell started from this one that Ctrl-C belongs to its parent. */
#define NESTED_VAR "NXSH_NESTED"

/* ============ Output ============ */

/* Write all of s; gives up on an error (a closed terminal is not fatal). */
static void put_n(int fd, const char *s, size_t n) {
    int spins = 0;
    while (n > 0) {
        long w = nxsys_write(fd, s, n);
        if (w == -EAGAIN_V || w == -EINTR_V) {
            if (++spins > 1000) return;
            nxsys_yield();
            continue;
        }
        if (w <= 0) return;
        s += w;
        n -= (size_t)w;
    }
}

static void put(int fd, const char *s) { if (s) put_n(fd, s, strlen(s)); }

static void put_u(int fd, long v) {
    char b[24];
    int i = 23;
    int neg = v < 0;
    unsigned long u = neg ? (unsigned long)(-(v + 1)) + 1u : (unsigned long)v;
    b[i] = '\0';
    do { b[--i] = (char)('0' + u % 10u); u /= 10u; } while (u && i > 1);
    if (neg) b[--i] = '-';
    put(fd, b + i);
}

static void log_line(const char *a, const char *b) {
    char msg[200];
    size_t n = 0;
    const char *parts[3] = { "[nxsh] ", a, b };
    for (int k = 0; k < 3; k++) {
        const char *p = parts[k];
        while (p && *p && n + 2 < sizeof(msg)) msg[n++] = *p++;
    }
    msg[n++] = '\n';
    msg[n] = '\0';
    nxsys_debug_print(msg);
}

static const char *err_text(long rc) {
    switch (-rc) {
    case 1:  return "not permitted";
    case 2:  return "no such file or folder";
    case 5:  return "input/output error";
    case 7:  return "argument list too long";
    case 8:  return "not a program this system can run";
    case 9:  return "bad file descriptor";
    case 11: return "try again (system busy)";
    case 12: return "out of memory";
    case 13: return "permission denied";
    case 14: return "bad address";
    case 17: return "already exists";
    case 20: return "not a folder";
    case 21: return "is a folder";
    case 22: return "invalid argument";
    case 23: case 24: return "too many open files";
    case 28: return "no space left";
    case 30: return "read-only volume";
    case 36: return "name too long";
    case 38: return "not supported by this kernel";
    default: return "error";
    }
}

static void say_err(int fd, const char *who, const char *what, const char *why) {
    put(fd, "nxsh: ");
    if (who) { put(fd, who); put(fd, ": "); }
    if (what) { put(fd, what); if (why) put(fd, ": "); }
    if (why) put(fd, why);
    put(fd, "\n");
}

static void set_status(int st) {
    if (st < 0) st = 1;
    if (st > 255) st = 255;
    g_status = st;
    int i = 0;
    char tmp[4];
    do { tmp[i++] = (char)('0' + st % 10); st /= 10; } while (st && i < 3);
    for (int k = 0; k < i; k++) g_status_str[k] = tmp[i - 1 - k];
    g_status_str[i] = '\0';
}

/* ============ Environment ============ */

static int env_find(const char *name, size_t len) {
    for (int i = 0; i < ENV_MAX; i++) {
        if (g_env_used[i] && strncmp(g_env[i], name, len) == 0 && g_env[i][len] == '=') return i;
    }
    return -1;
}

static const char *env_get_n(const char *name, size_t len) {
    int i = env_find(name, len);
    return i < 0 ? NULL : g_env[i] + len + 1;
}

static const char *env_get(const char *name) { return env_get_n(name, strlen(name)); }

/* 0, or -1 when the name/value is invalid or the table is full. */
static int env_set(const char *name, size_t nlen, const char *value) {
    if (!nxsh_name_valid(name, nlen) || !value) return -1;
    size_t vlen = strlen(value);
    if (nlen + 1 + vlen + 1 > ENV_ENTRY_MAX) return -1;
    if (!nxsh_utf8_valid(value, vlen)) return -1;
    for (size_t k = 0; k < vlen; k++) {
        unsigned char c = (unsigned char)value[k];
        if ((c < 0x20 && c != '\t') || c == 0x7F) return -1;
    }
    int i = env_find(name, nlen);
    if (i < 0) {
        for (int k = 0; k < ENV_MAX; k++) if (!g_env_used[k]) { i = k; break; }
        if (i < 0) return -1;
    }
    memcpy(g_env[i], name, nlen);
    g_env[i][nlen] = '=';
    memcpy(g_env[i] + nlen + 1, value, vlen + 1);
    g_env_used[i] = 1;
    return 0;
}

static void env_unset(const char *name, size_t nlen) {
    int i = env_find(name, nlen);
    if (i >= 0) { g_env_used[i] = 0; g_env[i][0] = '\0'; }
}

static char **env_vector(void) {
    int n = 0;
    for (int i = 0; i < ENV_MAX; i++) if (g_env_used[i]) g_envp[n++] = g_env[i];
    g_envp[n] = NULL;
    return g_envp;
}

/* Variable lookup for the parser: $? and the environment. */
static const char *lookup(void *ctx, const char *name, size_t len) {
    (void)ctx;
    if (len == 1 && name[0] == '?') return g_status_str;
    return env_get_n(name, len);
}

static void env_init(char **envp) {
    /* The parent's environment is untrusted: bad entries are skipped. */
    for (int i = 0; envp && envp[i] && i < 256; i++) {
        const char *e = envp[i];
        const char *eq = strchr(e, '=');
        if (!eq) continue;
        if (env_set(e, (size_t)(eq - e), eq + 1) < 0) log_line("skipped a bad environment entry", "");
    }
    g_nested = env_get(NESTED_VAR) != NULL;
    env_set(NESTED_VAR, sizeof(NESTED_VAR) - 1, "1");
    if (!env_get("PATH")) env_set("PATH", 4, "/bin:/apps");
    if (!env_get("HOME")) env_set("HOME", 4, "/Users");
    if (!env_get("SHELL")) env_set("SHELL", 5, "/bin/nxsh");
    env_set("TERM", 4, "nx");
}

static void update_pwd(void) {
    char cwd[PATH_MAX_B];
    long n = nxsys_getcwd(cwd, sizeof(cwd));
    if (n >= 0) { cwd[sizeof(cwd) - 1] = '\0'; env_set("PWD", 3, cwd); }
}

/* ============ Built-ins ============ */

typedef int (*builtin_fn)(int argc, char **argv, int out, int err);

static int bi_help(int argc, char **argv, int out, int err) {
    (void)argc; (void)argv; (void)err;
    put(out,
        "nxsh - NeolyxOS shell\n"
        "Built-ins:\n"
        "  cd [folder]        change the working folder (default $HOME)\n"
        "  pwd                print the working folder\n"
        "  echo [-n] words    print words\n"
        "  clear              clear the screen\n"
        "  env                list variables\n"
        "  export NAME=value  set a variable for programs started later\n"
        "  unset NAME         remove a variable\n"
        "  exit [status]      leave the shell\n"
        "  help               this text\n"
        "File commands (run one with no or wrong arguments for its usage):\n"
        "  ls  cat  cp  mv  rm  mkdir  rmdir\n"
        "Programs are found in $PATH (" );
    put(out, env_get("PATH") ? env_get("PATH") : "");
    put(out,
        ").\n"
        "Quotes: 'literal'  \"with $VARS\"   Pipes: a | b   Files: < in  > out  >> out  2> err  2>&1\n"
        "Keys: Left Right Home End Delete edit the line, Up Down bring back earlier lines.\n"
        "Earlier lines are kept until the shell ends, never saved; start a line with a space to not keep it.\n"
        "$? is the last status. Ctrl-C ends the running program, Ctrl-D on an empty line ends the shell.\n");
    return 0;
}

static int bi_pwd(int argc, char **argv, int out, int err) {
    (void)argc; (void)argv;
    char cwd[PATH_MAX_B];
    long n = nxsys_getcwd(cwd, sizeof(cwd));
    if (n < 0) { say_err(err, "pwd", NULL, err_text(n)); return 1; }
    cwd[sizeof(cwd) - 1] = '\0';
    put(out, cwd);
    put(out, "\n");
    return 0;
}

static int bi_cd(int argc, char **argv, int out, int err) {
    (void)out;
    if (argc > 2) { say_err(err, "cd", NULL, "too many arguments"); return 1; }
    const char *dir = argc > 1 ? argv[1] : env_get("HOME");
    if (!dir || !dir[0]) dir = "/";
    if (strlen(dir) >= PATH_MAX_B) { say_err(err, "cd", dir, err_text(-36)); return 1; }
    long rc = nxsys_chdir(dir);
    if (rc < 0) { say_err(err, "cd", dir, err_text(rc)); return 1; }
    update_pwd();
    return 0;
}

static int bi_echo(int argc, char **argv, int out, int err) {
    (void)err;
    int i = 1, nl = 1;
    if (argc > 1 && strcmp(argv[1], "-n") == 0) { nl = 0; i = 2; }
    for (; i < argc; i++) {
        put(out, argv[i]);
        if (i + 1 < argc) put(out, " ");
    }
    if (nl) put(out, "\n");
    return 0;
}

static int bi_clear(int argc, char **argv, int out, int err) {
    (void)argv;
    if (argc > 1) { say_err(err, "clear", NULL, "takes no arguments"); return 2; }
    put(out, "\x1b[H\x1b[2J");
    return 0;
}

static int bi_env(int argc, char **argv, int out, int err) {
    (void)argv;
    if (argc > 1) { say_err(err, "env", NULL, "takes no arguments (use export)"); return 2; }
    for (int i = 0; i < ENV_MAX; i++) {
        if (g_env_used[i]) { put(out, g_env[i]); put(out, "\n"); }
    }
    return 0;
}

static int bi_export(int argc, char **argv, int out, int err) {
    if (argc == 1) return bi_env(1, argv, out, err);
    int st = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *eq = strchr(a, '=');
        size_t nlen = eq ? (size_t)(eq - a) : strlen(a);
        if (!nxsh_name_valid(a, nlen)) { say_err(err, "export", a, "not a valid name"); st = 1; continue; }
        if (!eq) {
            if (!env_get_n(a, nlen) && env_set(a, nlen, "") < 0) { say_err(err, "export", a, "no room"); st = 1; }
            continue;
        }
        if (env_set(a, nlen, eq + 1) < 0) { say_err(err, "export", a, "value too long or no room"); st = 1; }
    }
    return st;
}

static int bi_unset(int argc, char **argv, int out, int err) {
    (void)out;
    int st = 0;
    for (int i = 1; i < argc; i++) {
        size_t n = strlen(argv[i]);
        if (!nxsh_name_valid(argv[i], n)) { say_err(err, "unset", argv[i], "not a valid name"); st = 1; continue; }
        env_unset(argv[i], n);
    }
    return st;
}

static int bi_exit(int argc, char **argv, int out, int err) {
    (void)out;
    if (argc > 2) { say_err(err, "exit", NULL, "too many arguments"); return 1; }
    int st = g_status;
    if (argc == 2) {
        const char *s = argv[1];
        long v = 0;
        if (!*s) { say_err(err, "exit", s, "needs a number 0-255"); return 2; }
        for (; *s; s++) {
            if (*s < '0' || *s > '9' || v > 255) { say_err(err, "exit", argv[1], "needs a number 0-255"); return 2; }
            v = v * 10 + (*s - '0');
        }
        if (v > 255) { say_err(err, "exit", argv[1], "needs a number 0-255"); return 2; }
        st = (int)v;
    }
    g_exit_requested = 1;
    return st;
}

typedef struct {
    const char *name;
    builtin_fn  fn;
    int         changes_shell;   /* cd/exit/export/unset: not inside a pipeline */
} builtin_t;

static const builtin_t g_builtins[] = {
    { "cd",     bi_cd,     1 },
    { "pwd",    bi_pwd,    0 },
    { "echo",   bi_echo,   0 },
    { "clear",  bi_clear,  0 },
    { "env",    bi_env,    0 },
    { "export", bi_export, 1 },
    { "unset",  bi_unset,  1 },
    { "exit",   bi_exit,   1 },
    { "help",   bi_help,   0 },
};

static const builtin_t *find_builtin(const char *name) {
    for (size_t i = 0; i < sizeof(g_builtins) / sizeof(g_builtins[0]); i++)
        if (strcmp(g_builtins[i].name, name) == 0) return &g_builtins[i];
    return NULL;
}

/* ============ Finding programs ============ */

/*
 * Resolve argv[0] to a program path in out (PATH_MAX_B bytes).
 * @return 0, or ST_NOT_FOUND / ST_CANNOT_RUN after printing why
 */
static int resolve(const char *name, char *out, int err) {
    size_t nlen = strlen(name);
    nxsys_stat_t st;

    if (nlen == 0) { say_err(err, NULL, "''", "command not found"); return ST_NOT_FOUND; }
    if (nlen >= PATH_MAX_B) { say_err(err, NULL, "command", err_text(-36)); return ST_NOT_FOUND; }

    if (strchr(name, '/')) {
        long rc = nxsys_stat(name, &st);
        if (rc < 0) { say_err(err, NULL, name, err_text(rc)); return ST_NOT_FOUND; }
        if ((st.st_mode & NXSYS_S_IFMT) != NXSYS_S_IFREG) { say_err(err, NULL, name, "is not a program"); return ST_CANNOT_RUN; }
        memcpy(out, name, nlen + 1);
        return 0;
    }

    const char *path = env_get("PATH");
    if (!path) path = "/bin:/apps";
    while (*path) {
        const char *end = strchr(path, ':');
        size_t dlen = end ? (size_t)(end - path) : strlen(path);
        /* Only absolute entries: "" or "." would run files from wherever
         * the user happens to be. */
        if (dlen > 0 && path[0] == '/' && dlen + 1 + nlen < PATH_MAX_B) {
            memcpy(out, path, dlen);
            size_t o = dlen;
            if (out[o - 1] != '/') out[o++] = '/';
            memcpy(out + o, name, nlen + 1);
            if (nxsys_stat(out, &st) >= 0 && (st.st_mode & NXSYS_S_IFMT) == NXSYS_S_IFREG) return 0;
        }
        if (!end) break;
        path = end + 1;
    }
    say_err(err, NULL, name, "command not found");
    return ST_NOT_FOUND;
}

/* ============ Running a pipeline ============ */

typedef struct {
    const builtin_t *bi;
    char             path[PATH_MAX_B];
    int              in, out, err;        /* fds in this process, -1 = none */
    int              own_in, own_out, own_err;   /* this command opened them */
    long             pid;
} stage_t;

static stage_t g_stage[NXSH_CMDS_MAX];
static int32_t g_pipes[NXSH_CMDS_MAX][2];

static void close_fd(int *fd) {
    if (*fd >= 3) nxsys_close(*fd);
    *fd = -1;
}

static int open_redirect(const char *path, int write, int append, int err, int *fd_out) {
    uint32_t flags = write ? (NXSYS_O_WRONLY | NXSYS_O_CREATE | (append ? NXSYS_O_APPEND : NXSYS_O_TRUNC))
                           : NXSYS_O_RDONLY;
    long fd = nxsys_open(path, flags | NXSH_O_CLOEXEC, 0644);
    if (fd == -22) fd = nxsys_open(path, flags, 0644);   /* kernel without CLOEXEC */
    if (fd < 0) { say_err(err, NULL, path, err_text(fd)); return -1; }
    *fd_out = (int)fd;
    return 0;
}

/* Exit status a person should hear about. */
static void report_status(const char *name, int st, int err) {
    if (st > 128 && st != 130 && st != 129) {
        put(err, "nxsh: ");
        put(err, name);
        put(err, ": stopped by the system (status ");
        put_u(err, st);
        put(err, ")\n");
    }
}

/*
 * Start one program of a pipeline; job 0 starts a new job. On a terminal the
 * new job is its foreground job before the program runs, so Ctrl-C always ends
 * it. A program that joins a job leaves the foreground alone: a nested shell
 * in that job may have handed it to its own program by now.
 * @return PID or a negative errno
 */
static int spawn_stage(stage_t *s, char **argv, uint32_t job) {
    uint32_t flags = NXSH_SPAWN_WAITABLE | (job ? 0 : NXSH_SPAWN_NEW_JOB);
    nxsh_spawn_fd_t map[3];
    uint32_t n = 0;
    int fds[3] = { s->in, s->out, s->err };
    for (int k = 0; k < 3; k++) {
        if (fds[k] >= 0 && (fds[k] >= 3 || g_std_open[fds[k]])) {
            map[n].child_fd = k;
            map[n].parent_fd = fds[k];
            n++;
        } else {
            flags |= NXSH_SPAWN_LOG_STDIO;
        }
    }
    nxsh_spawn_args_t a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.flags = flags;
    a.path = (uint64_t)(uintptr_t)s->path;
    a.argv = (uint64_t)(uintptr_t)argv;
    a.envp = (uint64_t)(uintptr_t)env_vector();
    a.fd_map = (uint64_t)(uintptr_t)map;
    a.fd_count = n;
    a.job = job;
    a.cwd = 0;
    a.pty_fd = 0;
    int front = g_on_pty && !job;
    if (front && g_have_spawn_fg) {
        a.flags = flags | NXSH_SPAWN_FG;
        long rc = nxsh_spawn_ex(&a);
        if (rc != -EINVAL_V) return (int)rc;
        a.flags = flags;                     /* a kernel without the flag */
    }
    long pid = nxsh_spawn_ex(&a);
    if (pid > 0 && front) {
        if (g_have_spawn_fg) log_line("no foreground start in this kernel; an early Ctrl-C can be lost", "");
        g_have_spawn_fg = 0;
        nxsh_pty_set_fg(0, (uint32_t)pid);
    }
    return (int)pid;
}

/*
 * The job of a pipeline has no live program left (its programs so far have
 * ended). Collect them.
 * @return 1 when Ctrl-C ended one, so the rest must not start; else 0
 */
static int collect_ended(int count) {
    int interrupted = 0;
    for (int i = 0; i < count; i++) {
        int32_t st = 0;
        if (g_stage[i].pid < 0) continue;
        if (nxsh_wait_ex((int)g_stage[i].pid, &st, NXSH_WAIT_NOHANG) != g_stage[i].pid) continue;
        g_stage[i].pid = -1;
        if (st == ST_INTERRUPT) interrupted = 1;
    }
    return interrupted;
}

/*
 * Take the terminal back after a program. The outer shell has made a nested
 * shell its foreground job, so that one puts its own job back: Ctrl-C then
 * still ends it. Any other shell must survive Ctrl-C: no foreground job.
 */
static void take_terminal_back(void) {
    uint32_t job = 0;
    if (g_nested) {
        nxsys_proc_entry_t e;
        long self = nxsys_getpid();
        memset(&e, 0, sizeof(e));
        if (self > 0 && nxsys_proc_info((uint32_t)self, &e, sizeof(e)) == 0) job = e.job;
        else log_line("cannot read the shell's own job", "");
    }
    if (nxsh_pty_set_fg(0, job) < 0) log_line("cannot take the terminal back", "");
}

/* Old kernels: spawn (13) without fds, so output cannot reach the terminal. */
static int run_without_spawn_ex(nxsh_pipeline_t *pl) {
    nxsh_cmd_t *c = &pl->cmd[0];
    if (pl->ncmd > 1 || c->in_path || c->out_path || c->err_path || c->err_to_out) {
        say_err(2, NULL, c->argv[0], "pipes and redirections for programs need spawn_ex, which this kernel lacks");
        return ST_CANNOT_RUN;
    }
    char path[PATH_MAX_B];
    int rc = resolve(c->argv[0], path, 2);
    if (rc) return rc;
    if (!g_warned_no_tty) {
        put(2, "nxsh: note: this kernel cannot connect programs to the terminal; their output is lost\n");
        g_warned_no_tty = 1;
    }
    long pid = nxsys_spawn(path, c->argv, NXSYS_SPAWN_WAITABLE);
    if (pid < 0) { say_err(2, NULL, c->argv[0], err_text(pid)); return ST_CANNOT_RUN; }
    int st = 0;
    long w = nxsys_wait(pid, &st);
    if (w < 0) return 1;
    report_status(c->argv[0], st, 2);
    return st & 0xFF;
}

static int run_pipeline(nxsh_pipeline_t *pl) {
    int n = pl->ncmd;
    int status = 0;
    int ok = 1;

    for (int i = 0; i < n; i++) {
        stage_t *s = &g_stage[i];
        s->bi = find_builtin(pl->cmd[i].argv[0]);
        s->in = s->out = s->err = -1;
        s->own_in = s->own_out = s->own_err = 0;
        s->pid = -1;
        s->path[0] = '\0';
        g_pipes[i][0] = g_pipes[i][1] = -1;
    }

    /* A lone built-in with no redirection runs on the shell's own fds. */
    if (n == 1 && g_stage[0].bi && !pl->cmd[0].in_path && !pl->cmd[0].out_path &&
        !pl->cmd[0].err_path && !pl->cmd[0].err_to_out) {
        /* No program will start: Ctrl-C can still end a nested shell whose
         * output nobody reads. */
        if (g_nested && g_on_pty) take_terminal_back();
        return g_stage[0].bi->fn(pl->cmd[0].argc, pl->cmd[0].argv, 1, 2);
    }

    /* Built-ins that change the shell make no sense in a pipeline. */
    for (int i = 0; i < n; i++) {
        if (n > 1 && g_stage[i].bi && g_stage[i].bi->changes_shell) {
            say_err(2, pl->cmd[i].argv[0], NULL, "cannot be used in a pipeline");
            return 1;
        }
    }

    /* Probe spawn_ex once, when the first program runs. */
    int any_program = 0;
    for (int i = 0; i < n; i++) if (!g_stage[i].bi) any_program = 1;
    if (any_program && g_have_spawn_ex < 0) {
        nxsh_spawn_args_t probe;
        memset(&probe, 0, sizeof(probe));    /* size 0: -EINVAL if present */
        g_have_spawn_ex = (nxsh_spawn_ex(&probe) == -ENOSYS_V) ? 0 : 1;
        log_line(g_have_spawn_ex ? "spawn_ex available" : "spawn_ex missing: programs get no terminal", "");
    }
    if (any_program && !g_have_spawn_ex) return run_without_spawn_ex(pl);

    /* 1. Find every program before starting any. */
    for (int i = 0; i < n && ok; i++) {
        if (!g_stage[i].bi) {
            int rc = resolve(pl->cmd[i].argv[0], g_stage[i].path, 2);
            if (rc) { status = rc; ok = 0; }
        }
    }

    /* 2. Pipes between stages. */
    for (int i = 0; i + 1 < n && ok; i++) {
        long rc = nxsh_pipe(g_pipes[i], NXSH_O_CLOEXEC);
        if (rc < 0) {
            say_err(2, NULL, "pipe", err_text(rc));
            status = 1;
            ok = 0;
        }
    }

    /* 3. Wire each stage: redirections win over pipes. */
    for (int i = 0; i < n && ok; i++) {
        stage_t *s = &g_stage[i];
        nxsh_cmd_t *c = &pl->cmd[i];
        s->in  = i > 0 ? g_pipes[i - 1][0] : 0;
        s->out = i + 1 < n ? g_pipes[i][1] : 1;
        s->err = 2;
        if (c->in_path) {
            if (open_redirect(c->in_path, 0, 0, 2, &s->in) < 0) { ok = 0; status = 1; break; }
            s->own_in = 1;
        }
        if (c->out_path) {
            if (open_redirect(c->out_path, 1, c->out_append, 2, &s->out) < 0) { ok = 0; status = 1; break; }
            s->own_out = 1;
        }
        if (c->err_path) {
            if (open_redirect(c->err_path, 1, c->err_append, 2, &s->err) < 0) { ok = 0; status = 1; break; }
            s->own_err = 1;
        } else if (c->err_to_out) {
            s->err = s->out;
        }
    }

    /* 4. Start the programs: the first one starts a job, the rest join it. */
    uint32_t job = 0;
    int started = 0;
    for (int i = 0; i < n && ok; i++) {
        stage_t *s = &g_stage[i];
        if (s->bi) continue;
        int pid = spawn_stage(s, pl->cmd[i].argv, job);
        if (pid == -EPERM_V && job) {
            /* A job ends with its last program, so nothing can join it once
             * the programs before this one are done: start a new job, unless
             * they are done because of Ctrl-C. */
            if (collect_ended(i)) { status = ST_INTERRUPT; ok = 0; break; }
            job = 0;
            pid = spawn_stage(s, pl->cmd[i].argv, 0);
        }
        if (pid < 0) {
            say_err(2, NULL, pl->cmd[i].argv[0], err_text(pid));
            status = (pid == -8 || pid == -13) ? ST_CANNOT_RUN : ST_NOT_FOUND;
            ok = 0;
            break;
        }
        s->pid = pid;
        if (!job) job = (uint32_t)pid;
        started = 1;
    }
    /* The programs have their own read ends and no built-in reads. With the
     * shell's closed, a built-in that waits on a program that does not read
     * goes on when that program ends, by itself or by Ctrl-C. */
    for (int i = 0; i < n; i++) close_fd(&g_pipes[i][0]);

    /* 5. Built-ins in the pipeline run here, writing into their pipe. */
    for (int i = 0; i < n && ok; i++) {
        stage_t *s = &g_stage[i];
        if (!s->bi) continue;
        int st = s->bi->fn(pl->cmd[i].argc, pl->cmd[i].argv, s->out, s->err);
        if (i == n - 1) status = st;
        /* Its end of the pipe closes now so the reader sees end of file. */
        if (i + 1 < n) close_fd(&g_pipes[i][1]);
    }

    /* 6. The shell keeps no pipe ends or files: readers see end of file
     * once the writers finish. */
    for (int i = 0; i < n; i++) {
        close_fd(&g_pipes[i][0]);
        close_fd(&g_pipes[i][1]);
        if (g_stage[i].own_in)  close_fd(&g_stage[i].in);
        if (g_stage[i].own_out) close_fd(&g_stage[i].out);
        if (g_stage[i].own_err) close_fd(&g_stage[i].err);
    }

    /* 7. Wait. */
    for (int i = 0; i < n; i++) {
        stage_t *s = &g_stage[i];
        if (s->pid < 0) continue;
        int32_t st = 0;
        long w = nxsh_wait_ex((int)s->pid, &st, 0);
        if (w == -ENOSYS_V) {
            int st2 = 0;
            w = nxsys_wait(s->pid, &st2);
            st = st2;
        }
        if (w < 0) st = 1;
        if (i == n - 1) {
            status = st & 0xFF;
            report_status(pl->cmd[i].argv[0], status, 2);
        }
    }
    if (started && g_on_pty) take_terminal_back();
    if (status == ST_INTERRUPT) put(1, "\n");
    return status;
}

/* ============ One line ============ */

static nxsh_pipeline_t g_pl;

static void run_line(const char *line, size_t len) {
    int rc = nxsh_parse(line, len, lookup, NULL, &g_pl);
    if (rc == NXSH_EMPTY) return;
    if (rc < 0) {
        put(2, "nxsh: ");
        put(2, nxsh_strerror(rc));
        put(2, " (at character ");
        put_u(2, (long)g_pl.err_pos + 1);
        put(2, ")\n");
        set_status(ST_SYNTAX);
        return;
    }
    set_status(run_pipeline(&g_pl));
}

/* ============ Reading lines from fd 0 ============ */

static char   g_in[NXSH_LINE_MAX + 2];
static size_t g_in_len = 0;
static int    g_discarding = 0;     /* skipping the rest of an over-long line */

/*
 * @return 1 with a line in line/len, 2 for a line that was too long
 *         (dropped), 0 at end of input, -1 on a read error
 */
static int read_line(char *line, size_t *len) {
    for (;;) {
        for (size_t k = 0; k < g_in_len; k++) {
            if (g_in[k] != '\n') continue;
            int dropped = g_discarding;
            if (!dropped) { memcpy(line, g_in, k); *len = k; }
            memmove(g_in, g_in + k + 1, g_in_len - k - 1);
            g_in_len -= k + 1;
            g_discarding = 0;
            return dropped ? 2 : 1;
        }
        if (g_in_len >= NXSH_LINE_MAX + 1) {      /* full and no newline */
            g_discarding = 1;
            g_in_len = 0;
        }
        long n = nxsys_read(0, g_in + g_in_len, sizeof(g_in) - g_in_len);
        if (n == -EINTR_V || n == -EAGAIN_V) { nxsys_yield(); continue; }
        if (n < 0) return -1;
        if (n == 0) {
            if (g_in_len && !g_discarding) {      /* last line without newline */
                memcpy(line, g_in, g_in_len);
                *len = g_in_len;
                g_in_len = 0;
                return 1;
            }
            return 0;
        }
        g_in_len += (size_t)n;
    }
}

/* The prompt text, in out (at least 2 * PATH_MAX_B bytes). */
static void prompt_text(char *o) {
    char cwd[PATH_MAX_B];
    long n = nxsys_getcwd(cwd, sizeof(cwd));
    if (n < 0) { cwd[0] = '?'; cwd[1] = '\0'; }
    cwd[sizeof(cwd) - 1] = '\0';
    const char *home = env_get("HOME");
    size_t hl = home ? strlen(home) : 0;
    strcpy(o, "nxsh ");                    /* 5 + 1 + PATH_MAX_B + 3 bytes at most */
    if (hl > 1 && strncmp(cwd, home, hl) == 0 && (cwd[hl] == '/' || cwd[hl] == '\0')) {
        strcat(o, "~");
        strcat(o, cwd + hl);
    } else {
        strcat(o, cwd);
    }
    strcat(o, g_status ? " ! " : " $ ");
}

/* ============ Editing a line on the terminal ============ */

static void edit_out(void *ctx, const char *s, size_t n) { (void)ctx; put_n(1, s, n); }

static int term_cols(void) {
    nxsh_pty_size_t sz = { 0, 0, 0, 0 };
    if (nxsh_pty_get_size(0, &sz) < 0 || sz.cols == 0) return 80;
    return sz.cols;
}

/*
 * Turn single-key input on (editing) or the usual mode back on (a program is
 * about to run, or the shell ends).
 *
 * A shell started from another shell leaves Ctrl-C to the kernel: it is that
 * shell's foreground job and ends like any other program.
 */
static int set_editing(int on) {
    uint32_t mode = g_run_mode;
    if (on) {
        mode = NXSH_PTY_ONLCR | NXSH_PTY_ICRNL;
        if (g_nested) mode |= NXSH_PTY_ISIG;
    }
    long rc = nxsh_pty_set_mode(0, mode);
    if (rc < 0) log_line("cannot change the terminal mode", "");
    return rc < 0 ? -1 : 0;
}

/*
 * Read one edited line from the PTY. Bytes are read one at a time, so what
 * was typed ahead for a program stays in the kernel for that program.
 * @return as read_line, and 3 for Ctrl-C
 */
static int edit_line(const char *prompt, char *line, size_t *len) {
    if (nxsh_edit_begin(&g_edit, &g_hist, prompt, term_cols(), edit_out, NULL) < 0) return -1;
    for (;;) {
        unsigned char c;
        long n = nxsys_read(0, &c, 1);
        if (n == -EINTR_V || n == -EAGAIN_V) { nxsys_yield(); continue; }
        if (n < 0) return -1;
        if (n == 0) return 0;                   /* the terminal is gone */
        nxsh_edit_resize(&g_edit, term_cols());
        switch (nxsh_edit_feed(&g_edit, c)) {
        case NXSH_EDIT_DONE:
            memcpy(line, g_edit.buf, g_edit.len);
            *len = g_edit.len;
            nxsh_hist_add(&g_hist, line, *len);
            return 1;
        case NXSH_EDIT_TOO_LONG: return 2;
        case NXSH_EDIT_CANCEL:   return 3;
        case NXSH_EDIT_EOF:      return 0;
        default: break;
        }
    }
}

/* One line for the main loop, edited when the terminal allows it. */
static int next_line(char *line, size_t *len) {
    if (!g_on_pty) return read_line(line, len);
    static char text[2 * PATH_MAX_B];
    /* At its prompt a nested shell is the foreground job. Once it has the
     * line it is not, so that a Ctrl-C before the program starts is kept for
     * that program and does not end this shell. */
    if (g_nested) take_terminal_back();
    prompt_text(text);
    if (g_can_edit && set_editing(1) == 0) {
        int r = edit_line(text, line, len);
        if (g_nested) nxsh_pty_set_fg(0, 0);
        /* If this fails, programs would run without echo and Ctrl-C */
        if (set_editing(0) < 0 && r == 1) { put(2, "nxsh: the terminal does not respond; line not run\n"); return -1; }
        return r;
    }
    g_can_edit = 0;                             /* the kernel's line editing still works */
    put(1, text);
    int r = read_line(line, len);
    if (r == 0) put(1, "\n");
    return r;
}

/* ============ Entry ============ */

int main(int argc, char **argv, char **envp) {
    env_init(envp);
    update_pwd();

    for (int fd = 0; fd < 3; fd++) {
        long t = nxsh_fd_ctl(fd, NXSH_FD_GET_TYPE, 0);
        g_std_open[fd] = (t > 0);
        if (fd == 0 && t == NXSH_FD_TYPE_PTY_SLAVE) g_on_pty = 1;
    }
    /* Kernels without fd.ctl: assume the fds are there; writes fail
     * harmlessly if not. */
    if (!g_std_open[0] && !g_std_open[1] && nxsh_fd_ctl(0, NXSH_FD_GET_TYPE, 0) == -ENOSYS_V) {
        g_std_open[0] = g_std_open[1] = g_std_open[2] = 1;
    }
    log_line(g_on_pty ? "started on a terminal" : "started without a terminal", "");

    if (argc >= 2 && strcmp(argv[1], "-c") == 0) {
        if (argc != 3) { put(2, "usage: nxsh [-c 'command line']\n"); return ST_SYNTAX; }
        run_line(argv[2], strlen(argv[2]));
        return g_status;
    }
    if (argc > 1) { put(2, "usage: nxsh [-c 'command line']\n"); return ST_SYNTAX; }

    if (!g_std_open[0]) {
        log_line("no input on fd 0; nothing to do", "");
        return 1;
    }

    /* Banner and prompt only on a terminal: commands piped in (or read
     * from a file) produce their own output and nothing else. */
    if (g_on_pty) put(1, "NeolyxOS shell. Type 'help' for commands.\n");
    if (g_on_pty) {
        long mode = nxsh_pty_get_mode(0);
        if (mode >= 0) { g_run_mode = (uint32_t)mode; g_can_edit = 1; }
        nxsh_hist_init(&g_hist);
    }
    static char line[NXSH_LINE_MAX + 2];
    while (!g_exit_requested) {
        size_t len = 0;
        int r = next_line(line, &len);
        if (r == 0) break;                                   /* Ctrl-D / end of input */
        if (r == 3) { set_status(130); continue; }           /* Ctrl-C */
        if (r < 0) { log_line("input closed", ""); break; }
        if (r == 2) {
            put(2, "nxsh: line too long (1024 bytes at most); ignored\n");
            set_status(ST_SYNTAX);
            continue;
        }
        run_line(line, len);
    }
    nxsh_hist_wipe(&g_hist);
    log_line("exiting", "");
    return g_status;
}
