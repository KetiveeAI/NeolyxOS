/*
 * Host test: what decides whether the desktop may be started again.
 *   - the limit of 3 restarts in 5 minutes (kernel/src/core/restart_limit.c)
 *   - the check that the desktop image in memory is unchanged
 *     (kernel/src/core/boot_image.c)
 *
 * Copyright (c) 2026 KetiveeAI
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include "core/boot_image.h"
#include "core/restart_limit.h"

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

/* What boot_image.c needs from the kernel */
static uint64_t reserved_at, reserved_size;
void serial_puts(const char *s) { (void)s; }
void serial_puthex(uint64_t v) { (void)v; }
void pmm_reserve_region(uint64_t start, uint64_t size) { reserved_at = start; reserved_size = size; }

#define W RESTART_LIMIT_WINDOW_MS

static void test_limit(void) {
    restart_limit_t rl;
    memset(&rl, 0, sizeof(rl));

    /* The first crash may come at time 0 */
    CHECK(restart_limit_allow(&rl, 0) == 1);
    CHECK(restart_limit_allow(&rl, 0) == 2);
    CHECK(restart_limit_allow(&rl, 1000) == 3);
    CHECK(restart_limit_allow(&rl, 1001) == 0);
    CHECK(restart_limit_allow(&rl, W - 1) == 0);
    /* The two from time 0 stop counting after exactly 5 minutes */
    CHECK(restart_limit_allow(&rl, W) == 2);
    CHECK(restart_limit_allow(&rl, W) == 3);
    CHECK(restart_limit_allow(&rl, W + 999) == 0);
    CHECK(restart_limit_allow(&rl, W + 1000) == 3);

    /* A refused restart is not counted, so it does not extend the wait */
    restart_limit_reset(&rl);
    for (uint32_t i = 1; i <= 3; i++) CHECK(restart_limit_allow(&rl, 5000) == i);
    for (uint64_t t = 5001; t < 5000 + W; t += 7919) CHECK(restart_limit_allow(&rl, t) == 0);
    CHECK(restart_limit_allow(&rl, 5000 + W) == 1);

    /* Rare crashes are always followed by a restart */
    restart_limit_reset(&rl);
    for (uint64_t n = 0; n < 1000; n++) CHECK(restart_limit_allow(&rl, n * W) == 1);

    /* The clock goes back: the old ones still count */
    restart_limit_reset(&rl);
    for (uint32_t i = 1; i <= 3; i++) CHECK(restart_limit_allow(&rl, 9 * W) == i);
    CHECK(restart_limit_allow(&rl, 10) == 0);

    /* The largest times do not wrap */
    restart_limit_reset(&rl);
    for (uint32_t i = 1; i <= 3; i++) CHECK(restart_limit_allow(&rl, UINT64_MAX - 1) == i);
    CHECK(restart_limit_allow(&rl, UINT64_MAX) == 0);

    /* Bad input */
    CHECK(restart_limit_allow(NULL, 0) == 0);
    restart_limit_reset(NULL);
    rl.count = 77;
    CHECK(restart_limit_allow(&rl, 0) == 0);
    restart_limit_reset(&rl);
    CHECK(restart_limit_allow(&rl, 0) == 1);

    /* Against a plain model, with random crash times */
    static uint64_t past[4000];
    uint32_t seed = 12345, n = 0;
    uint64_t now = 0;
    restart_limit_reset(&rl);
    for (int i = 0; i < 4000; i++) {
        seed = seed * 1103515245u + 12345u;
        now += (seed >> 8) % (W / 2);
        uint32_t recent = 0;
        for (uint32_t k = 0; k < n; k++) recent += now - past[k] < W;
        uint32_t want = recent < 3 ? recent + 1 : 0;
        CHECK(restart_limit_allow(&rl, now) == want);
        if (want) past[n++] = now;
    }
}

static void test_image(void) {
    enum { SIZE = 3 * 4096 + 77 };
    const uint64_t at = 0x60000000ULL;      /* below 4 GB, outside the user window */
    uint8_t *img = mmap((void *)(uintptr_t)at, 4 * 4096, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    CHECK(img == (uint8_t *)(uintptr_t)at);
    if (img != (uint8_t *)(uintptr_t)at) return;
    for (int i = 0; i < SIZE; i++) img[i] = (uint8_t)(i * 31 + (i >> 8));
    memcpy(img, "\x7F" "ELF", 4);

    CHECK(boot_desktop_image_check() == -1);                /* no image yet */
    CHECK(boot_desktop_image_init(at, SIZE, 0) == -1);      /* refused by the loader fields */
    CHECK(boot_desktop_image_check() == -1);

    CHECK(boot_desktop_image_init(at, SIZE, BOOT_DESKTOP_MAGIC) == 0);
    CHECK(reserved_at == at && reserved_size == 4 * 4096);
    CHECK(boot_desktop_image_check() == 0);
    CHECK(boot_desktop_image_check() == 0);                 /* can be repeated */

    /* One changed bit anywhere is found, and putting it back is accepted */
    for (int i = 0; i < SIZE; i += 101) {
        img[i] ^= (uint8_t)(1u << (i % 8));
        CHECK(boot_desktop_image_check() == -1);
        img[i] ^= (uint8_t)(1u << (i % 8));
    }
    img[SIZE - 1] ^= 0x80;
    CHECK(boot_desktop_image_check() == -1);
    img[SIZE - 1] ^= 0x80;
    CHECK(boot_desktop_image_check() == 0);

    /* The rest of the last page is not part of the image */
    img[SIZE] ^= 1;
    CHECK(boot_desktop_image_check() == 0);

    /* After a refused image the old hash is not used any more */
    CHECK(boot_desktop_image_init(at, 10, BOOT_DESKTOP_MAGIC) == -1);
    CHECK(boot_desktop_image_check() == -1);
}

int main(void) {
    test_limit();
    test_image();
    printf("%d checks, %d failed\nRESULT: %s\n", checks, failed, failed ? "FAIL" : "PASS");
    return failed != 0;
}
