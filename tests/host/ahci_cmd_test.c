/*
 * Host unit test for the AHCI command completion rules
 * (kernel/include/drivers/ahci_cmd.h), used by kernel/src/drivers/ahci.c.
 *
 * Checks report 2026-12-02 item 1: a command whose slot bit never clears
 * must end in AHCI_ERR_TIMEOUT, never AHCI_OK; error interrupts and the
 * drive's ERR/DF status bits fail the command; the wait is bounded both by
 * time and, when the clock does not move (no cycle counter and interrupts
 * off), by the poll limit; transfers one PRD cannot carry are refused.
 *
 * Build and run from the repository root:
 *   gcc -std=c11 -O1 -Wall -Wextra -Ikernel/include -o /tmp/ahci_cmd_test \
 *       tests/host/ahci_cmd_test.c
 *   /tmp/ahci_cmd_test
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include "drivers/ahci_cmd.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

#define SLOT0 (1u << 0)

/* ------------------------------------------------------------------ */
/* A simulated port: what PxCI/PxIS/PxTFD read as on each poll.        */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t done_after;    /* polls until the slot bit clears (0 = never) */
    uint32_t error_after;   /* polls until PxIS.TFES is set (0 = never) */
    uint32_t final_tfd;     /* PxTFD once the command has finished */
    uint32_t ms_per_poll;   /* PIT ms per poll; 0 = clock stopped */
    uint32_t clock_stops_after; /* clock stops after this many polls (0 = never) */
} sim_t;

/*
 * Same loop as ahci_run_slot0() in the driver: poll, decide with
 * ahci_cmd_poll, bound with ahci_wait_expired. Returns the result
 * code and the number of polls through *polls.
 */
static int sim_run(const sim_t *s, uint32_t timeout_ms, uint64_t spin_cap, uint64_t *polls) {
    uint64_t now = 1000;
    ahci_wait_t wait;
    ahci_wait_begin(&wait, now);
    uint32_t n = 0;
    int rc;
    for (;;) {
        n++;
        uint32_t ci = (s->done_after && n >= s->done_after) ? 0 : SLOT0;
        uint32_t is = (s->error_after && n >= s->error_after) ? AHCI_PxIS_TFES : 0;
        uint32_t tfd = ci ? AHCI_TFD_BSY : s->final_tfd;
        rc = ahci_cmd_poll(ci, is, tfd, SLOT0);
        if (rc != AHCI_POLL_PENDING) break;
        if (!(s->clock_stops_after && n >= s->clock_stops_after)) now += s->ms_per_poll;
        if (ahci_wait_expired(&wait, now, timeout_ms, spin_cap)) {
            rc = AHCI_ERR_TIMEOUT;
            break;
        }
        if (n > 100000000u) { rc = 99; break; }   /* test guard, never expected */
    }
    if (polls) *polls = n;
    return rc;
}

static void test_poll_rules(void) {
    printf("[ahci_cmd_poll]\n");
    CHECK(ahci_cmd_poll(SLOT0, 0, AHCI_TFD_BSY, SLOT0) == AHCI_POLL_PENDING, "slot bit set: pending");
    CHECK(ahci_cmd_poll(0, 0, 0x50, SLOT0) == AHCI_OK, "slot bit clear, DRDY|DSC: ok");
    CHECK(ahci_cmd_poll(0x6, 0, 0x50, SLOT0) == AHCI_OK, "other slots busy: ours is done");
    CHECK(ahci_cmd_poll(SLOT0, AHCI_PxIS_TFES, 0x51, SLOT0) == AHCI_ERR_DEVICE,
          "task file error while slot still set: device error, not pending");
    CHECK(ahci_cmd_poll(0, AHCI_PxIS_TFES, 0x50, SLOT0) == AHCI_ERR_DEVICE, "TFES after completion");
    CHECK(ahci_cmd_poll(SLOT0, AHCI_PxIS_HBFS, 0, SLOT0) == AHCI_ERR_DEVICE, "host bus fatal");
    CHECK(ahci_cmd_poll(SLOT0, AHCI_PxIS_HBDS, 0, SLOT0) == AHCI_ERR_DEVICE, "host bus data error");
    CHECK(ahci_cmd_poll(SLOT0, AHCI_PxIS_IFS, 0, SLOT0) == AHCI_ERR_DEVICE, "interface fatal");
    CHECK(ahci_cmd_poll(0, 1u, 0x50, SLOT0) == AHCI_OK, "D2H register FIS interrupt is not an error");
    CHECK(ahci_cmd_poll(0, 0, 0x51, SLOT0) == AHCI_ERR_DEVICE, "completed with STS.ERR: device error");
    CHECK(ahci_cmd_poll(0, 0, 0x70, SLOT0) == AHCI_ERR_DEVICE, "completed with STS.DF: device error");
    CHECK(ahci_cmd_poll(0, 0, 0x50, 0) == AHCI_ERR_INVALID, "empty slot mask refused");
    CHECK(ahci_port_ready(0x50), "DRDY only: ready");
    CHECK(!ahci_port_ready(0x80), "BSY: not ready");
    CHECK(!ahci_port_ready(0x58), "DRQ: not ready");
}

/* The answer of a poll at @now of a wait that began at @start, after @still
 * polls without the clock moving */
static int expired(uint64_t start, uint64_t now, uint64_t still, uint32_t timeout_ms, uint64_t cap) {
    ahci_wait_t w = { start, now, still };
    return ahci_wait_expired(&w, now, timeout_ms, cap);
}

static void test_deadline(void) {
    printf("[ahci_wait_expired]\n");
    CHECK(!expired(100, 100, 0, 5000, 1000), "no time, few polls");
    CHECK(!expired(100, 5099, 0, 5000, 1000), "4999 ms: not yet");
    CHECK(expired(100, 5100, 0, 5000, 1000), "5000 ms: expired");
    CHECK(expired(100, 100, 999, 5000, 1000), "clock stopped: poll limit ends it");
    CHECK(!expired(100, 100, 998, 5000, 1000), "one poll short of the limit");
    CHECK(!expired(100, 50, 0, 5000, 1000), "clock going back: not a huge interval");
    CHECK(expired(0, 0xFFFFFFFFFFFFFFFFull, 0, 1, 1000), "far future: expired");
    CHECK(AHCI_CMD_TIMEOUT_MS == 15000u, "a command may take 15 s");

    /* A computer with fast registers: many polls in every millisecond */
    ahci_wait_t w;
    uint64_t polls = 0;
    ahci_wait_begin(&w, 0);
    while (!ahci_wait_expired(&w, polls / 100, 5000, 1000)) polls++;
    CHECK(polls == 500000, "clock running: only time ends the wait, however many polls");
}

static void test_simulated_commands(void) {
    printf("[simulated commands]\n");
    uint64_t polls = 0;

    /* The reported bug: the slot never clears. Must time out, not succeed. */
    sim_t never = { 0, 0, 0x50, 1, 0 };
    CHECK(sim_run(&never, AHCI_CMD_TIMEOUT_MS, AHCI_SPIN_CAP, &polls) == AHCI_ERR_TIMEOUT,
          "never completes, clock running: timeout");
    CHECK(polls <= AHCI_CMD_TIMEOUT_MS + 1, "clock running: ends by PIT time, not the poll limit");

    sim_t never_stopped = { 0, 0, 0x50, 0, 0 };
    CHECK(sim_run(&never_stopped, AHCI_CMD_TIMEOUT_MS, 5000, &polls) == AHCI_ERR_TIMEOUT,
          "never completes, interrupts off (clock stopped): timeout");
    CHECK(polls == 5000, "clock stopped: exactly the poll limit");

    /* The clock moves in polls 1 to 9; poll 9 is the first one that counts */
    sim_t clock_stops = { 0, 0, 0x50, 1, 10 };
    CHECK(sim_run(&clock_stops, AHCI_CMD_TIMEOUT_MS, 20000, &polls) == AHCI_ERR_TIMEOUT,
          "clock stops part way: still bounded");
    CHECK(polls == 20008, "clock stops part way: poll limit ends it");

    sim_t fast = { 3, 0, 0x50, 1, 0 };
    CHECK(sim_run(&fast, AHCI_CMD_TIMEOUT_MS, AHCI_SPIN_CAP, &polls) == AHCI_OK, "completes: ok");
    CHECK(polls == 3, "completes on the third poll");

    sim_t slow = { 14000, 0, 0x50, 1, 0 };
    CHECK(sim_run(&slow, AHCI_CMD_TIMEOUT_MS, AHCI_SPIN_CAP, NULL) == AHCI_OK,
          "slow drive (14 s) within the 15 s limit: ok");

    sim_t too_slow = { 16000, 0, 0x50, 1, 0 };
    CHECK(sim_run(&too_slow, AHCI_CMD_TIMEOUT_MS, AHCI_SPIN_CAP, NULL) == AHCI_ERR_TIMEOUT,
          "drive slower than 15 s: timeout");

    sim_t tfes = { 0, 7, 0x51, 1, 0 };
    CHECK(sim_run(&tfes, AHCI_CMD_TIMEOUT_MS, AHCI_SPIN_CAP, &polls) == AHCI_ERR_DEVICE,
          "task file error, slot never clears: device error");
    CHECK(polls == 7, "device error reported at once, without waiting for the timeout");

    sim_t bad_status = { 2, 0, 0x51, 1, 0 };
    CHECK(sim_run(&bad_status, AHCI_CMD_TIMEOUT_MS, AHCI_SPIN_CAP, NULL) == AHCI_ERR_DEVICE,
          "completes with ERR in the final status: device error");
}

static void test_transfer_limits(void) {
    printf("[ahci_transfer_valid]\n");
    CHECK(!ahci_transfer_valid(0, 0), "zero sectors refused");
    CHECK(ahci_transfer_valid(0, 1), "one sector");
    CHECK(ahci_transfer_valid(0, AHCI_MAX_SECTORS_PER_CMD), "4 MiB (one PRD) accepted");
    CHECK(!ahci_transfer_valid(0, AHCI_MAX_SECTORS_PER_CMD + 1), "over 4 MiB refused");
    CHECK(ahci_transfer_valid((1ull << 48) - 1, 1), "last LBA48 sector");
    CHECK(!ahci_transfer_valid((1ull << 48) - 1, 2), "range past LBA48 refused");
    CHECK(!ahci_transfer_valid(1ull << 48, 1), "LBA beyond 48 bits refused");
    CHECK(!ahci_transfer_valid(0xFFFFFFFFFFFFFFFFull, 1), "wrapping range refused");
}

static void test_bounce(void) {
    printf("[ahci_dma_needs_bounce]\n");
    const uint64_t G4 = 1ull << 32;
    CHECK(!ahci_dma_needs_bounce(AHCI_CAP_S64A, 8 * G4, 4096), "64-bit controller reaches everything");
    CHECK(!ahci_dma_needs_bounce(0, G4 - 4096, 4096), "32-bit: buffer that ends at 4 GB");
    CHECK(ahci_dma_needs_bounce(0, G4 - 4096, 4097), "32-bit: buffer that crosses 4 GB");
    CHECK(ahci_dma_needs_bounce(0, G4, 512), "32-bit: buffer above 4 GB");
    CHECK(ahci_dma_needs_bounce(0x7FFFFFFFu, G4, 512), "other CAP bits do not matter");
    CHECK(ahci_dma_needs_bounce(0, ~0ull - 100, 512), "32-bit: wrapping buffer");
}

static void test_codes(void) {
    printf("[result codes]\n");
    int codes[] = { AHCI_OK, AHCI_ERR_INVALID, AHCI_ERR_TIMEOUT, AHCI_ERR_DEVICE,
                    AHCI_ERR_BUSY, AHCI_ERR_PORT_DOWN };
    int n = (int)(sizeof(codes) / sizeof(codes[0]));
    for (int i = 0; i < n; i++) {
        if (i > 0) CHECK(codes[i] < 0, "every error code is negative (callers test != 0 and < 0)");
        for (int j = i + 1; j < n; j++) {
            CHECK(codes[i] != codes[j], "codes are distinct");
            CHECK(strcmp(ahci_err_name(codes[i]), ahci_err_name(codes[j])) != 0, "names are distinct");
        }
    }
    CHECK(AHCI_POLL_PENDING > 0, "pending is not an error and not ok");
    CHECK(strcmp(ahci_err_name(AHCI_ERR_TIMEOUT), "timeout") == 0, "timeout is named in logs");
}

int main(void) {
    printf("AHCI command completion rules test\n");
    test_poll_rules();
    test_deadline();
    test_simulated_commands();
    test_transfer_limits();
    test_bounce();
    test_codes();
    printf("%d checks, %d failed\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
