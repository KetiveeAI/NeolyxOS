/*
 * NeolyxOS Store - download one store file and check it (see nxfetch.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxfetch.h"

#include <string.h>

#include "nxcrypto/sha2.h"

#define ID_LEN       16                 /* hash digits in our file names */
#define OURS         ".store-"
#define OURS_LEN     7
#define NOTE_MAX     256
#define FILES_MAX    4096u              /* folder entries nxf_clean looks at */

/* ============ Names and paths ============ */

int nxf_name_ok(const char *name) {
    if (!name) return 0;
    size_t n = 0;
    while (n <= 100 && name[n]) n++;
    if (n == 0 || n > 100 || name[0] == ' ' || name[n - 1] == ' ' || name[n - 1] == '.') return 0;
    if (name[0] == '.' && strncmp(name, OURS, OURS_LEN) != 0) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == ' ' || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

/* out = a b c d; 0, or -1 when it does not fit */
static int join(char *out, size_t cap, const char *a, const char *b, const char *c, const char *d) {
    const char *part[4] = { a, b, c, d };
    size_t n = 0;
    for (int i = 0; i < 4; i++) {
        size_t l = strlen(part[i]);
        if (l >= cap - n) { out[0] = '\0'; return -1; }
        memcpy(out + n, part[i], l);
        n += l;
    }
    out[n] = '\0';
    return 0;
}

static void hex_id(const uint8_t *hash, char out[ID_LEN + 1]) {
    static const char d[] = "0123456789abcdef";
    for (int i = 0; i < ID_LEN / 2; i++) {
        out[2 * i] = d[hash[i] >> 4];
        out[2 * i + 1] = d[hash[i] & 15];
    }
    out[ID_LEN] = '\0';
}

static void put_dec(char out[21], uint64_t v) {
    char t[20];
    int n = 0, i = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) out[i++] = t[--n];
    out[i] = '\0';
}

/* Decimal digits at *p, which moves past them; -1 for none or too many */
static int get_dec(const char **p, uint64_t *out) {
    uint64_t v = 0;
    int n = 0;
    for (; **p >= '0' && **p <= '9'; (*p)++) {
        if (++n > 18) return -1;
        v = v * 10 + (uint64_t)(**p - '0');
    }
    *out = v;
    return n ? 0 : -1;
}

/* ============ Reading back ============ */

/* SHA-256 and size of a file. 0, or -1 when it cannot be read */
static int hash_file(const nxf_env_t *e, const char *path, uint8_t *buf, uint8_t out[NXF_HASH_LEN], uint64_t *size) {
    nxc_sha256_ctx c;
    int h = e->open(e->ctx, path, NXF_READ);
    if (h < 0) return -1;
    int rc = nxc_sha256_init(&c) == NXC_OK ? 0 : -1;
    uint64_t total = 0;
    while (rc == 0) {
        long n = e->read(e->ctx, h, buf, NXF_BUFFER);
        if (n == 0) break;
        if (n < 0 || (size_t)n > NXF_BUFFER || nxc_sha256_update(&c, buf, (size_t)n) != NXC_OK) rc = -1;
        else total += (uint64_t)n;
    }
    e->close(e->ctx, h);
    if (nxc_sha256_final(&c, out) != NXC_OK) rc = -1;
    *size = total;
    return rc;
}

/* 1 the job's file, 0 something else, -1 unreadable */
static int is_file(const nxf_env_t *e, const char *path, const nxf_job_t *job, uint8_t *buf) {
    uint8_t hash[NXF_HASH_LEN];
    uint64_t size;
    int64_t on_disk = e->size(e->ctx, path);
    if (on_disk == -1) return 0;
    if (on_disk < 0) return -1;
    if ((uint64_t)on_disk != job->size) return 0;
    if (hash_file(e, path, buf, hash, &size) != 0) return -1;
    return size == job->size && memcmp(hash, job->sha256, NXF_HASH_LEN) == 0;
}

/* ============ Notes ============ */

/*
 * The file system keeps no dates, so a small file next to the part says when
 * the download began and what it will be called:
 *   store-download 1\nstarted <unix time>\nfile <name>\n
 */
static int write_note(const nxf_env_t *e, const char *path, uint64_t started, const char *name) {
    char text[NOTE_MAX], num[21];
    put_dec(num, started);
    if (join(text, sizeof(text), "store-download 1\nstarted ", num, "\nfile ", name) != 0) return -1;
    size_t n = strlen(text);
    text[n++] = '\n';
    int h = e->open(e->ctx, path, NXF_FRESH);
    if (h < 0) return -1;
    int rc = e->write(e->ctx, h, (const uint8_t *)text, n);
    if (rc >= 0) rc = e->flush(e->ctx, h);
    if (e->close(e->ctx, h) < 0 && rc >= 0) rc = -1;
    return rc < 0 ? rc : 0;
}

/* 0, or -1 when it is not a note */
static int read_note(const nxf_env_t *e, const char *path, uint64_t *started, char name[NOTE_MAX]) {
    static const char head[] = "store-download 1\nstarted ";
    char text[NOTE_MAX];
    int h = e->open(e->ctx, path, NXF_READ);
    if (h < 0) return -1;
    size_t n = 0;
    while (n < sizeof(text) - 1) {
        long r = e->read(e->ctx, h, (uint8_t *)text + n, sizeof(text) - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    e->close(e->ctx, h);
    text[n] = '\0';
    const char *p = text + sizeof(head) - 1;
    if (strlen(text) != n || strncmp(text, head, sizeof(head) - 1) != 0 || get_dec(&p, started) != 0 ||
        strncmp(p, "\nfile ", 6) != 0) return -1;
    p += 6;
    size_t l = strcspn(p, "\n");
    if (p[l] != '\n' || p[l + 1] != '\0') return -1;
    memcpy(name, p, l);
    name[l] = '\0';
    return nxf_name_ok(name) ? 0 : -1;
}

/* ============ One request ============ */

typedef enum {
    GOT_ALL = 0,
    TRY_AGAIN,             /* the connection failed; what arrived is kept */
    NOT_THE_FILE,          /* an answer that cannot be the rest of our file */
    GIVE_UP                /* job result in run_t.result */
} outcome_t;

typedef struct {
    const nxf_job_t *job;
    const nxf_env_t *e;
    nxf_work_t *w;
    const char *part;
    int h;
    uint64_t start;        /* bytes the part had; the range asked for */
    uint64_t have;         /* bytes received, with start */
    uint64_t unflushed;
    uint64_t limit;
    size_t fill;           /* bytes in w->buf */
    int checked;           /* the head was looked at */
    outcome_t outcome;
    nxf_result_t result;
} run_t;

static outcome_t give_up(run_t *r, nxf_result_t why) {
    r->result = why;
    return r->outcome = GIVE_UP;
}

static int spill(run_t *r) {
    if (r->fill == 0) return 0;
    int rc = r->e->write(r->e->ctx, r->h, r->w->buf, r->fill);
    if (rc < 0) {
        (void)give_up(r, rc == NXF_WRITE_FULL ? NXF_ERR_FULL : NXF_ERR_DISK);
        return -1;
    }
    r->unflushed += r->fill;
    r->fill = 0;
    if (r->unflushed >= NXF_FLUSH_EVERY) {
        if (r->e->flush(r->e->ctx, r->h) < 0) {
            (void)give_up(r, NXF_ERR_DISK);
            return -1;
        }
        r->unflushed = 0;
    }
    return 0;
}

/* "bytes <start>-<size-1>/<size>", nothing else */
static int range_ok(const char *v, uint64_t start, uint64_t size) {
    uint64_t a, b, t;
    if (!v || strncmp(v, "bytes ", 6) != 0) return 0;
    v += 6;
    if (get_dec(&v, &a) != 0 || *v++ != '-' || get_dec(&v, &b) != 0 || *v++ != '/' || get_dec(&v, &t) != 0 || *v) return 0;
    return a == start && t == size && b == size - 1;
}

/* Decide about an answer from its head. GOT_ALL: go on with the body */
static outcome_t check_head(run_t *r) {
    const nxh_response *a = &r->w->resp;
    const nxf_job_t *j = r->job;
    r->checked = 1;
    r->w->status = a->status;
    if (a->status == 408 || a->status == 429 || a->status >= 500) return r->outcome = TRY_AGAIN;
    if (a->status == 416 && r->start > 0) return r->outcome = NOT_THE_FILE;
    if (a->status != 200 && a->status != 206) return give_up(r, NXF_ERR_SERVER);
    const char *coding = nxh_response_header(a, "Content-Encoding");
    if (coding && strcmp(coding, "identity") != 0) return r->outcome = NOT_THE_FILE;
    if (a->status == 206) {
        if (r->start == 0 || !range_ok(nxh_response_header(a, "Content-Range"), r->start, j->size)) return r->outcome = NOT_THE_FILE;
    } else if (r->start > 0) {
        /* The range was ignored: this is the whole file, from its first byte */
        r->e->close(r->e->ctx, r->h);
        r->h = r->e->open(r->e->ctx, r->part, NXF_FRESH);
        if (r->h < 0) return give_up(r, NXF_ERR_DISK);
        r->start = r->have = 0;
    }
    const char *length = nxh_response_header(a, "Content-Length");
    if (length && j->hashed) {
        uint64_t n;
        if (get_dec(&length, &n) != 0 || *length || n != j->size - r->start) return r->outcome = NOT_THE_FILE;
    }
    return r->outcome = GOT_ALL;
}

static int on_body(void *ctx, const uint8_t *d, size_t n) {
    run_t *r = ctx;
    if (!r->checked && check_head(r) != GOT_ALL) return 1;
    if (n > r->limit - r->have) {
        r->outcome = NOT_THE_FILE;
        return 1;
    }
    r->have += n;
    while (n) {
        size_t k = NXF_BUFFER - r->fill < n ? NXF_BUFFER - r->fill : n;
        memcpy(r->w->buf + r->fill, d, k);
        r->fill += k;
        d += k;
        n -= k;
        if (r->fill < NXF_BUFFER) continue;
        if (spill(r) != 0) return 1;
        if (r->e->progress(r->e->ctx, r->have, r->job->hashed ? r->job->size : 0) != 0) {
            (void)give_up(r, NXF_ERR_STOPPED);
            return 1;
        }
    }
    return 0;
}

static outcome_t one_request(run_t *r, nxh_client *client) {
    const nxf_job_t *j = r->job;
    char range[32], num[21];
    nxh_header h[1];
    nxh_request rq;
    nxh_options o;
    memset(&rq, 0, sizeof(rq));
    memset(&o, 0, sizeof(o));
    r->have = r->start;
    r->fill = 0;
    r->unflushed = 0;
    r->checked = 0;
    r->outcome = GOT_ALL;
    r->result = NXF_ERR_OFFLINE;
    r->limit = j->hashed ? j->size : j->max_size;
    r->w->status = 0;
    memset(&r->w->resp, 0, sizeof(r->w->resp));
    rq.method = NXH_GET;
    rq.url = j->url;
    if (r->start > 0) {
        put_dec(num, r->start);
        if (join(range, sizeof(range), "bytes=", num, "-", "") != 0) return give_up(r, NXF_ERR_ARG);
        h[0].name = "Range";
        h[0].value = range;
        rq.headers = h;
        rq.header_count = 1;
    }
    o.roots = j->roots;
    o.total_timeout_ms = j->total_ms;
    o.io_timeout_ms = j->io_timeout_ms;
    o.no_redirects = 1;
    o.max_body = r->limit;
    o.body_fn = on_body;
    o.body_ctx = r;

    r->h = r->e->open(r->e->ctx, r->part, r->start > 0 ? NXF_APPEND : NXF_FRESH);
    if (r->h < 0) return give_up(r, NXF_ERR_DISK);
    int rc = nxh_request_run(client, &rq, &o, &r->w->resp);
    r->w->http_rc = rc;
    /* An answer without a body, or one refused before its body */
    if (!r->checked && r->w->resp.status >= 200) (void)check_head(r);

    /* Keep what arrived, whatever comes next */
    if (r->h >= 0) {
        int stopped = r->outcome == GIVE_UP && (r->result == NXF_ERR_DISK || r->result == NXF_ERR_FULL);
        if (!stopped && spill(r) == 0 && r->e->flush(r->e->ctx, r->h) < 0) (void)give_up(r, NXF_ERR_DISK);
        if (r->e->close(r->e->ctx, r->h) < 0 && r->outcome != GIVE_UP) (void)give_up(r, NXF_ERR_DISK);
        r->h = -1;
    }
    if (r->outcome != GOT_ALL) return r->outcome;

    switch (rc) {
    case NXH_OK:
        /* Without a length in the answer a cut can look like the end */
        if (j->hashed && r->have != j->size) return TRY_AGAIN;
        return r->have ? GOT_ALL : NOT_THE_FILE;
    case NXH_ERR_BODY_TOO_LARGE: return NOT_THE_FILE;
    case NXH_ERR_RESOLVE: case NXH_ERR_CONNECT: case NXH_ERR_TIMEOUT: case NXH_ERR_IO: case NXH_ERR_TRUNCATED:
        return TRY_AGAIN;
    case NXH_ERR_NO_ROOTS: return give_up(r, NXF_ERR_CERTIFICATE);
    case NXH_ERR_TLS:
        if (r->w->resp.tls_rc == NXT_TLS_ERR_CERTIFICATE) return give_up(r, NXF_ERR_CERTIFICATE);
        return TRY_AGAIN;
    case NXH_ERR_UNAVAILABLE: case NXH_ERR_RANDOM: return give_up(r, NXF_ERR_OFFLINE);
    case NXH_ERR_ARG: case NXH_ERR_URL: case NXH_ERR_URL_SCHEME: case NXH_ERR_URL_IDN:
    case NXH_ERR_URL_USERINFO: case NXH_ERR_URL_IPV6: return give_up(r, NXF_ERR_ARG);
    default: return give_up(r, NXF_ERR_SERVER);      /* it does not speak HTTP as it should */
    }
}

/* ============ A whole download ============ */

/* Give the finished part its name; w->path receives it */
static nxf_result_t finish(const nxf_job_t *j, const nxf_env_t *e, nxf_work_t *w, const char *part) {
    char name[NXF_PATH_MAX], tail[3] = "-2";
    if (join(w->path, sizeof(w->path), j->folder, "/", j->name, "") != 0) return NXF_ERR_ARG;
    if (!j->hashed) {
        if (e->remove(e->ctx, w->path) < 0) return NXF_ERR_DISK;
    } else {
        const char *dot = strrchr(j->name, '.');
        size_t stem = dot && dot != j->name ? (size_t)(dot - j->name) : strlen(j->name);
        for (;;) {
            int same = is_file(e, w->path, j, w->buf);
            if (same == 1) return e->remove(e->ctx, part) < 0 ? NXF_ERR_DISK : NXF_OK;
            if (same == 0 && e->size(e->ctx, w->path) == -1) break;
            if (tail[1] > '9') return NXF_ERR_DISK;
            memcpy(name, j->name, stem);
            name[stem] = '\0';
            if (join(w->path, sizeof(w->path), j->folder, "/", name, tail) != 0) return NXF_ERR_ARG;
            size_t n = strlen(w->path);
            if (join(w->path + n, sizeof(w->path) - n, j->name + stem, "", "", "") != 0) return NXF_ERR_ARG;
            tail[1]++;
        }
    }
    if (e->rename(e->ctx, part, w->path) < 0) return NXF_ERR_DISK;
    int h = e->open(e->ctx, w->path, NXF_READ);
    if (h < 0) return NXF_ERR_DISK;
    int rc = e->flush(e->ctx, h);
    e->close(e->ctx, h);
    return rc < 0 ? NXF_ERR_DISK : NXF_OK;
}

static int env_ok(const nxf_env_t *e) {
    return e && e->size && e->open && e->write && e->read && e->flush && e->close && e->remove && e->rename &&
           e->free_bytes && e->find && e->sleep && e->now && e->progress && e->retrying;
}

static int job_ok(const nxf_job_t *j) {
    if (!j || !j->url || !j->folder || j->folder[0] != '/' || !nxf_name_ok(j->name)) return 0;
    if (strncmp(j->url, "https://", 8) != 0 && !(j->allow_http && strncmp(j->url, "http://", 7) == 0)) return 0;
    return j->hashed ? j->size > 0 && j->size <= NXF_SIZE_MAX : j->max_size > 0 && j->max_size <= NXF_SIZE_MAX;
}

nxf_result_t nxf_run(const nxf_job_t *job, const nxf_env_t *e, nxh_client *client, nxf_work_t *w) {
    static const uint32_t wait_s[NXF_TRIES] = { 2, 8, 30 };
    char part[NXF_PATH_MAX], note[NXF_PATH_MAX], base[NXF_PATH_MAX], id[ID_LEN + 1];
    if (!env_ok(e) || !job_ok(job) || !client || !w) return NXF_ERR_ARG;
    w->http_rc = 0;
    w->status = 0;
    w->path[0] = '\0';
    note[0] = '\0';
    if (job->hashed) {
        hex_id(job->sha256, id);
        if (join(base, sizeof(base), job->folder, "/" OURS, id, "") != 0 || join(note, sizeof(note), base, ".note", "", "") != 0)
            return NXF_ERR_ARG;
        /* Downloaded before and not installed yet? */
        if (join(w->path, sizeof(w->path), job->folder, "/", job->name, "") != 0) return NXF_ERR_ARG;
        if (is_file(e, w->path, job, w->buf) == 1) return NXF_OK;
        w->path[0] = '\0';
    } else if (join(base, sizeof(base), job->folder, "/", job->name, "") != 0) {
        return NXF_ERR_ARG;
    }
    if (join(part, sizeof(part), base, ".part", "", "") != 0) return NXF_ERR_ARG;

    run_t r;
    memset(&r, 0, sizeof(r));
    r.job = job;
    r.e = e;
    r.w = w;
    r.part = part;
    r.h = -1;
    int tries = 0, wrong = 0;
    nxf_result_t out;
    for (;;) {
        int64_t have = job->hashed ? e->size(e->ctx, part) : -1;
        if (have == -2) { out = NXF_ERR_DISK; break; }
        if (have < 0) have = 0;
        if (job->hashed && (uint64_t)have > job->size) {
            if (e->remove(e->ctx, part) < 0) { out = NXF_ERR_DISK; break; }
            have = 0;
        }
        r.start = (uint64_t)have;
        outcome_t got = GOT_ALL;
        if (!job->hashed || r.start < job->size) {
            uint64_t room, need = (job->hashed ? job->size - r.start : job->max_size) + job->extra_space + NXF_RESERVE;
            if (e->free_bytes(e->ctx, job->folder, &room) >= 0 && room < need) { out = NXF_ERR_FULL; break; }
            uint64_t t;
            char kept[NOTE_MAX];
            if (job->hashed && read_note(e, note, &t, kept) != 0) {
                int n = write_note(e, note, e->now(e->ctx), job->name);
                if (n < 0) { out = n == NXF_WRITE_FULL ? NXF_ERR_FULL : NXF_ERR_DISK; break; }
            }
            if (e->progress(e->ctx, r.start, job->hashed ? job->size : 0) != 0) { out = NXF_ERR_STOPPED; break; }
            got = one_request(&r, client);
        }
        if (got == GIVE_UP) { out = r.result; break; }
        if (got == TRY_AGAIN) {
            if (tries == NXF_TRIES) { out = w->status >= 400 ? NXF_ERR_SERVER : NXF_ERR_OFFLINE; break; }
            if (e->retrying(e->ctx, wait_s[tries]) != 0) { out = NXF_ERR_STOPPED; break; }
            e->sleep(e->ctx, wait_s[tries] * 1000u);
            tries++;
            continue;
        }
        if (got == GOT_ALL) {
            /* What counts is what the disk holds, not what arrived */
            int good = job->hashed ? is_file(e, part, job, w->buf) : e->size(e->ctx, part) == (int64_t)r.have;
            if (good < 0) { out = NXF_ERR_DISK; break; }
            if (good) {
                (void)e->progress(e->ctx, job->hashed ? job->size : r.have, job->hashed ? job->size : r.have);
                out = finish(job, e, w, part);
                break;
            }
        }
        /* Not the file: once more from its first byte, then no more */
        if (e->remove(e->ctx, part) < 0) { out = NXF_ERR_DISK; break; }
        if (wrong++) { out = NXF_ERR_DAMAGED; break; }
    }
    if (out == NXF_OK) return NXF_OK;
    w->path[0] = '\0';
    /* An empty part (the server had no such file) is nothing to go on from */
    if (!job->hashed || out == NXF_ERR_FULL || out == NXF_ERR_DISK || out == NXF_ERR_DAMAGED ||
        e->size(e->ctx, part) == 0 || e->size(e->ctx, part) == -1) {
        (void)e->remove(e->ctx, part);
        if (job->hashed) (void)e->remove(e->ctx, note);
    }
    return out;
}

/* ============ Old downloads ============ */

/* 1 part, 2 note, 0 neither; id receives the hash digits */
static int our_kind(const char *name, char id[ID_LEN + 1]) {
    if (strncmp(name, OURS, OURS_LEN) != 0) return 0;
    const char *p = name + OURS_LEN;
    for (int i = 0; i < ID_LEN; i++) {
        if (!((p[i] >= '0' && p[i] <= '9') || (p[i] >= 'a' && p[i] <= 'f'))) return 0;
        id[i] = p[i];
    }
    id[ID_LEN] = '\0';
    if (strcmp(p + ID_LEN, ".part") == 0) return 1;
    return strcmp(p + ID_LEN, ".note") == 0 ? 2 : 0;
}

/* Delete the finished file if it still is what was downloaded */
static int drop_finished(const char *folder, const nxf_env_t *e, nxf_work_t *w, const char *name, const char *id) {
    char path[NXF_PATH_MAX], now_id[ID_LEN + 1];
    uint8_t hash[NXF_HASH_LEN];
    uint64_t size;
    if (join(path, sizeof(path), folder, "/", name, "") != 0) return 0;
    int64_t on_disk = e->size(e->ctx, path);
    if (on_disk <= 0 || (uint64_t)on_disk > NXF_SIZE_MAX || hash_file(e, path, w->buf, hash, &size) != 0) return 0;
    hex_id(hash, now_id);
    return strcmp(now_id, id) == 0 && e->remove(e->ctx, path) >= 0;
}

int nxf_clean(const char *folder, const nxf_env_t *e, nxf_work_t *w) {
    if (!folder || folder[0] != '/' || !env_ok(e) || !w) return -1;
    uint64_t now = e->now(e->ctx);
    if (now == 0) return 0;                       /* no clock: nothing is old */
    int gone = 0;
    uint32_t i = 0;
    for (uint32_t round = 0; round < FILES_MAX; round++) {
        char name[NXF_PATH_MAX], path[NXF_PATH_MAX], other[NXF_PATH_MAX], id[ID_LEN + 1], file[NOTE_MAX];
        int f = e->find(e->ctx, folder, i, name, sizeof(name));
        if (f < 0) return -1;
        if (f == 0) break;
        int kind = our_kind(name, id);
        if (kind == 0 || join(path, sizeof(path), folder, "/", name, "") != 0) { i++; continue; }
        if (kind == 1) {
            /* A part is written after its note; without one it is a leftover */
            if (join(other, sizeof(other), folder, "/" OURS, id, ".note") != 0 || e->size(e->ctx, other) != -1) { i++; continue; }
            if (e->remove(e->ctx, path) < 0) { i++; continue; }
            gone++;
            continue;
        }
        uint64_t started;
        int known = read_note(e, path, &started, file) == 0;
        uint64_t age = known ? (now > started ? now - started : started - now) : NXF_KEEP_SECONDS + 1;
        if (age <= NXF_KEEP_SECONDS) { i++; continue; }
        if (known) gone += drop_finished(folder, e, w, file, id);
        if (join(other, sizeof(other), folder, "/" OURS, id, ".part") == 0 && e->size(e->ctx, other) != -1 &&
            e->remove(e->ctx, other) >= 0) gone++;
        if (e->remove(e->ctx, path) < 0) { i++; continue; }
        i = 0;                                    /* the folder's order may have changed */
    }
    return gone;
}

/* ============ Text ============ */

const char *nxf_word(nxf_result_t r) {
    switch (r) {
    case NXF_OK:              return "ok";
    case NXF_ERR_ARG:         return "argument";
    case NXF_ERR_OFFLINE:     return "offline";
    case NXF_ERR_CERTIFICATE: return "certificate";
    case NXF_ERR_SERVER:      return "server";
    case NXF_ERR_DAMAGED:     return "damaged";
    case NXF_ERR_FULL:        return "full";
    case NXF_ERR_DISK:        return "disk";
    case NXF_ERR_STOPPED:     return "stopped";
    }
    return "unknown";
}

const char *nxf_strerror(nxf_result_t r) {
    switch (r) {
    case NXF_OK:              return "downloaded and checked";
    case NXF_ERR_ARG:         return "the request is not valid";
    case NXF_ERR_OFFLINE:     return "the server could not be reached or the connection kept breaking";
    case NXF_ERR_CERTIFICATE: return "the server's certificate is not trusted; check the date";
    case NXF_ERR_SERVER:      return "the server does not have the file or answered with an error";
    case NXF_ERR_DAMAGED:     return "the server sent something else than the file, twice";
    case NXF_ERR_FULL:        return "there is not enough disk space";
    case NXF_ERR_DISK:        return "the disk could not read or save the file";
    case NXF_ERR_STOPPED:     return "stopped";
    }
    return "unknown error";
}
