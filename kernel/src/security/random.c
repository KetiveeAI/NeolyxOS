/*
 * NeolyxOS kernel CSPRNG and the random.get syscall (57)
 *
 * Spec: docs/kernel/proposals/random.md (Beta ABI batch). Summary:
 *
 *   Pool    a SHA-512 context; every input is absorbed as
 *           source id || length || value.
 *   Seed    when credited entropy reaches 256 bits,
 *           key = SHA-256(pool digest || "NX-RANDOM-SEED" || counter).
 *   Output  ChaCha20 (RFC 8439) keystream under that key with fast key
 *           erasure: every request also draws 32 bytes that replace the
 *           key, so a later state leak reveals nothing about earlier
 *           output.
 *   Reseed  every 60 s or 1 MiB of output: key = SHA-256(key || pool
 *           digest), after mixing fresh RDSEED/RDRAND values.
 *
 * Sources and credit toward the 256-bit seed:
 *   RDSEED  64 bits per good read     RDRAND  32 bits per good read
 *   CPU timing jitter (TSC deltas around a memory walk): 1 bit per 64
 *           samples, only when the block shows at least 2 distinct deltas
 *   random_add_event(): mixed, never credited
 * A hardware source that fails CF=0 ten times in a row, repeats its last
 * value or returns all ones is disabled for this boot and logged.
 *
 * Concurrency: one CPU, kernel not preemptible, so the generator needs no
 * lock. random_add_event() may run in an interrupt handler and only
 * writes a small ring that the next request mixes in.
 *
 * Only primitives from lib/nxcrypto are used (they pass their published
 * vectors on the host). No random output is ever logged.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <stdint.h>

#include "security/random.h"
#include "core/nx_random.h"
#include "core/syscall.h"

#include "nxcrypto/aead.h"
#include "nxcrypto/common.h"
#include "nxcrypto/sha2.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);
extern uint64_t pit_get_ticks(void);

/* ============ Tunables ============ */

#define SEED_BITS            256u
#define RESEED_INTERVAL_MS   60000u
#define RESEED_BYTES         (1024u * 1024u)
#define HW_RETRIES           10
#define JITTER_SAMPLES       64           /* per credited bit */
#define BOOT_JITTER_BLOCKS   4096u        /* boot budget: at most 4096 blocks */
#define WAIT_JITTER_BLOCKS   8192u        /* per random_get_bytes_wait call */
#define EVENT_RING           64u

/* Source ids absorbed into the pool */
#define SRC_BOOT     0x10u
#define SRC_RDSEED   0x11u
#define SRC_RDRAND   0x12u
#define SRC_JITTER   0x13u
#define SRC_EVENT    0x14u

/* ============ State ============ */

static nxc_sha512_ctx g_pool;
static int      g_pool_ready;
static uint32_t g_credit_bits;
static int      g_seeded;
static uint8_t  g_key[NXC_CHACHA20_KEY_LEN];
static uint64_t g_nonce_counter;
static uint64_t g_seed_counter;
static uint64_t g_bytes_since_reseed;
static uint64_t g_last_reseed_ms;

static int      g_rdseed_ok;
static int      g_rdrand_ok;
static uint64_t g_rdseed_last;
static uint64_t g_rdrand_last;
static int      g_rdseed_have_last;
static int      g_rdrand_have_last;

/* Bits credited per source, for the seeding log line */
static uint32_t g_bits_rdseed;
static uint32_t g_bits_rdrand;
static uint32_t g_bits_jitter;

/* Interrupt-side event ring (single producer per slot index; overflow
 * just overwrites old values, which are uncredited anyway) */
static volatile uint32_t g_ev_head;
static uint32_t          g_ev_tail;
static volatile uint64_t g_ev_value[EVENT_RING];
static volatile uint32_t g_ev_source[EVENT_RING];

/* Memory walked by the jitter collector */
static uint8_t g_jitter_mem[4096];

/* Output staging for random.get; the kernel is not preemptible, so one
 * buffer serves every caller. Wiped after each use. */
static uint8_t g_out[NX_RANDOM_MAX];

/* ============ Helpers ============ */

static void log_dec(uint64_t v) {
    char buf[21];
    int i = 0;
    if (v == 0) { serial_putc('0'); return; }
    while (v && i < 20) { buf[i++] = (char)('0' + v % 10); v /= 10; }
    while (i--) serial_putc(buf[i]);
}

static inline uint64_t rdtsc64(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void cpuid2(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b, uint32_t *c) {
    uint32_t aa = leaf, bb, cc = sub, d;
    __asm__ volatile("cpuid" : "+a"(aa), "=b"(bb), "+c"(cc), "=d"(d));
    *a = aa;
    *b = bb;
    *c = cc;
}

static void pool_absorb(uint32_t source, const void *data, uint32_t len) {
    if (!g_pool_ready) {
        nxc_sha512_init(&g_pool);
        g_pool_ready = 1;
    }
    uint8_t hdr[8];
    for (int i = 0; i < 4; i++) {
        hdr[i] = (uint8_t)(source >> (8 * i));
        hdr[4 + i] = (uint8_t)(len >> (8 * i));
    }
    nxc_sha512_update(&g_pool, hdr, sizeof(hdr));
    nxc_sha512_update(&g_pool, data, len);
}

static void pool_absorb_u64(uint32_t source, uint64_t v) {
    pool_absorb(source, &v, sizeof(v));
}

/* Digest of the pool so far, without ending it */
static void pool_peek(uint8_t out[NXC_SHA512_DIGEST_LEN]) {
    nxc_sha512_ctx copy = g_pool;
    nxc_sha512_final(&copy, out);
    nxc_memzero(&copy, sizeof(copy));
    /* Absorbing the act of peeking keeps two peeks from ever matching */
    pool_absorb_u64(SRC_BOOT, ++g_seed_counter);
}

/* ============ Hardware sources ============ */

static int hw_rdseed(uint64_t *out) {
    for (int i = 0; i < HW_RETRIES; i++) {
        uint64_t v;
        uint8_t ok;
        __asm__ volatile("rdseed %0; setc %1" : "=r"(v), "=qm"(ok) :: "cc");
        if (ok) { *out = v; return 1; }
    }
    return 0;
}

static int hw_rdrand(uint64_t *out) {
    for (int i = 0; i < HW_RETRIES; i++) {
        uint64_t v;
        uint8_t ok;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok) :: "cc");
        if (ok) { *out = v; return 1; }
    }
    return 0;
}

/* Read one value from a hardware source with the health checks.
 * Returns 1 and mixes the value in when it is usable. */
static int hw_read(int is_seed, uint64_t *v) {
    int *enabled = is_seed ? &g_rdseed_ok : &g_rdrand_ok;
    uint64_t *last = is_seed ? &g_rdseed_last : &g_rdrand_last;
    int *have_last = is_seed ? &g_rdseed_have_last : &g_rdrand_have_last;
    const char *name = is_seed ? "RDSEED" : "RDRAND";

    if (!*enabled) return 0;
    int got = is_seed ? hw_rdseed(v) : hw_rdrand(v);
    if (!got) {
        serial_puts("[RANDOM] ");
        serial_puts(name);
        serial_puts(" returned no value 10 times in a row; disabled for this boot\n");
        *enabled = 0;
        return 0;
    }
    if (*v == ~0ULL || (*have_last && *v == *last)) {
        serial_puts("[RANDOM] ");
        serial_puts(name);
        serial_puts(" returned a stuck value; disabled for this boot\n");
        *enabled = 0;
        return 0;
    }
    *last = *v;
    *have_last = 1;
    pool_absorb_u64(is_seed ? SRC_RDSEED : SRC_RDRAND, *v);
    return 1;
}

static void hw_collect(uint32_t want_bits) {
    uint64_t v;
    uint32_t got = 0;
    while (got < want_bits && g_rdseed_ok) {
        if (!hw_read(1, &v)) break;
        got += 64;
        g_bits_rdseed += 64;
    }
    while (got < want_bits && g_rdrand_ok) {
        if (!hw_read(0, &v)) break;
        got += 32;
        g_bits_rdrand += 32;
    }
    g_credit_bits += got;
    v = 0;
}

/* ============ Timing jitter ============ */

/* One block of JITTER_SAMPLES TSC deltas. Credits 1 bit when the deltas
 * take at least two distinct values. */
static void jitter_block(void) {
    uint64_t deltas[JITTER_SAMPLES];
    uint32_t idx = (uint32_t)rdtsc64();

    for (int s = 0; s < JITTER_SAMPLES; s++) {
        uint64_t t0 = rdtsc64();
        /* Dependent walk: each address depends on the last byte read */
        for (int k = 0; k < 32; k++) {
            idx = idx * 1103515245u + 12345u + g_jitter_mem[idx & 4095u];
            g_jitter_mem[(idx >> 7) & 4095u] ^= (uint8_t)idx;
        }
        deltas[s] = rdtsc64() - t0;
    }

    int distinct = 0;
    for (int s = 1; s < JITTER_SAMPLES && distinct < 2; s++) {
        if (deltas[s] != deltas[0]) distinct = 2;
    }
    if (distinct == 0) distinct = 1;

    pool_absorb(SRC_JITTER, deltas, sizeof(deltas));
    nxc_memzero(deltas, sizeof(deltas));
    if (distinct >= 2) {
        g_credit_bits++;
        g_bits_jitter++;
    }
}

/* ============ Generator ============ */

static void mix_events(void) {
    uint32_t head = g_ev_head;
    uint32_t n = 0;
    while (g_ev_tail != head && n < EVENT_RING) {
        uint32_t i = g_ev_tail % EVENT_RING;
        uint64_t rec[2] = { g_ev_source[i], g_ev_value[i] };
        pool_absorb(SRC_EVENT, rec, sizeof(rec));
        g_ev_tail++;
        n++;
    }
    g_ev_tail = head;
}

/* Key the output generator from the pool (first seed or reseed) */
static void rekey(void) {
    uint8_t digest[NXC_SHA512_DIGEST_LEN];
    nxc_sha256_ctx h;

    pool_peek(digest);
    nxc_sha256_init(&h);
    if (g_seeded) {
        nxc_sha256_update(&h, g_key, sizeof(g_key));
        nxc_sha256_update(&h, digest, sizeof(digest));
    } else {
        static const char label[] = "NX-RANDOM-SEED";
        nxc_sha256_update(&h, digest, sizeof(digest));
        nxc_sha256_update(&h, label, sizeof(label) - 1);
        nxc_sha256_update(&h, &g_seed_counter, sizeof(g_seed_counter));
    }
    nxc_sha256_final(&h, g_key);
    nxc_memzero(&h, sizeof(h));
    nxc_memzero(digest, sizeof(digest));

    g_bytes_since_reseed = 0;
    g_last_reseed_ms = pit_get_ticks();
}

static void try_seed(void) {
    if (!g_seeded && g_credit_bits >= SEED_BITS) {
        rekey();
        g_seeded = 1;
    }
}

/* Produce len bytes into out. Caller has checked g_seeded. */
static int generate(uint8_t *out, size_t len) {
    mix_events();

    uint64_t now = pit_get_ticks();
    if (g_bytes_since_reseed >= RESEED_BYTES ||
        now - g_last_reseed_ms >= RESEED_INTERVAL_MS) {
        hw_collect(128);
        pool_absorb_u64(SRC_BOOT, rdtsc64());
        rekey();
    }

    uint8_t nonce[NXC_CHACHA20_NONCE_LEN] = {0};
    uint64_t ctr = ++g_nonce_counter;
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(ctr >> (8 * i));

    /* Block 0 gives the next key (fast key erasure); output starts at 1 */
    uint8_t next[64] = {0};
    int rc = nxc_chacha20_xor(next, next, sizeof(next), g_key, nonce, 0);
    if (rc == NXC_OK && len > 0) {
        for (size_t i = 0; i < len; i++) out[i] = 0;
        rc = nxc_chacha20_xor(out, out, len, g_key, nonce, 1);
    }
    for (uint32_t i = 0; i < NXC_CHACHA20_KEY_LEN; i++) g_key[i] = next[i];
    nxc_memzero(next, sizeof(next));

    if (rc != NXC_OK) {
        nxc_memzero(out, len);
        serial_puts("[RANDOM] ERROR: ChaCha20 failed; no output\n");
        return -EIO;
    }
    g_bytes_since_reseed += len;
    return 0;
}

/* ============ Kernel API ============ */

int random_is_seeded(void) {
    return g_seeded;
}

int random_get_bytes(void *buf, size_t len) {
    if (!buf && len) return -EINVAL;
    if (!g_seeded) return -EAGAIN;
    return generate((uint8_t *)buf, len);
}

int random_get_bytes_wait(void *buf, size_t len) {
    if (!buf && len) return -EINVAL;
    for (uint32_t i = 0; !g_seeded && i < WAIT_JITTER_BLOCKS; i++) {
        jitter_block();
        try_seed();
    }
    if (!g_seeded) {
        serial_puts("[RANDOM] WARNING: still not seeded; request refused\n");
        return -EAGAIN;
    }
    return generate((uint8_t *)buf, len);
}

void random_add_event(uint32_t source, uint64_t value) {
    uint32_t i = g_ev_head % EVENT_RING;
    g_ev_source[i] = source;
    g_ev_value[i] = value ^ rdtsc64();
    g_ev_head++;
}

int random_init(void) {
    static int done = 0;
    if (done) return g_seeded ? 0 : -EAGAIN;
    done = 1;

    uint64_t t_start = rdtsc64();

    /* Uncredited boot state */
    pool_absorb_u64(SRC_BOOT, t_start);
    pool_absorb_u64(SRC_BOOT, pit_get_ticks());
    pool_absorb(SRC_BOOT, &g_pool, 8);  /* address-space layout hint */

    uint32_t a, b, c;
    cpuid2(0, 0, &a, &b, &c);
    uint32_t max_leaf = a;
    cpuid2(1, 0, &a, &b, &c);
    g_rdrand_ok = (int)((c >> 30) & 1u);
    if (max_leaf >= 7) {
        cpuid2(7, 0, &a, &b, &c);
        g_rdseed_ok = (int)((b >> 18) & 1u);
    }

    hw_collect(SEED_BITS);

    uint32_t blocks = 0;
    while (g_credit_bits < SEED_BITS && blocks < BOOT_JITTER_BLOCKS) {
        jitter_block();
        blocks++;
    }
    try_seed();

    uint64_t cycles = rdtsc64() - t_start;
    serial_puts("[RANDOM] sources: RDSEED ");
    serial_puts(g_rdseed_ok ? "yes" : "no");
    serial_puts(", RDRAND ");
    serial_puts(g_rdrand_ok ? "yes" : "no");
    serial_puts(", jitter yes. Credited bits: RDSEED ");
    log_dec(g_bits_rdseed);
    serial_puts(", RDRAND ");
    log_dec(g_bits_rdrand);
    serial_puts(", jitter ");
    log_dec(g_bits_jitter);
    serial_puts(" (");
    log_dec(blocks);
    serial_puts(" blocks, ");
    log_dec(cycles / 1000000u);
    serial_puts(" M cycles)\n");

    if (!g_seeded) {
        serial_puts("[RANDOM] WARNING: not seeded at boot; random.get waits and collects more\n");
        return -EAGAIN;
    }
    serial_puts("[RANDOM] seeded\n");
    return 0;
}

/* ============ random.get (57) ============ */

int64_t sys_random_get_impl(uint64_t buf, uint64_t len, uint64_t flags,
                            uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;

    if (flags & ~(uint64_t)NX_RANDOM_NONBLOCK) return -EINVAL;
    if (len == 0 || len > NX_RANDOM_MAX) return -EINVAL;
    if (syscall_validate_ptr((void *)buf, (size_t)len, 1) != 0) return -EFAULT;

    int rc;
    if (!g_seeded && (flags & NX_RANDOM_NONBLOCK)) return -EAGAIN;
    rc = g_seeded ? random_get_bytes(g_out, (size_t)len)
                  : random_get_bytes_wait(g_out, (size_t)len);
    if (rc != 0) {
        nxc_memzero(g_out, (size_t)len);
        return rc;
    }

    rc = syscall_copy_to_user((void *)buf, g_out, (size_t)len);
    nxc_memzero(g_out, (size_t)len);
    if (rc != 0) return -EFAULT;
    return (int64_t)len;
}
