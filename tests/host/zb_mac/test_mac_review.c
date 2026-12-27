// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Tests added in review: shortest and longest frames, overlapping use of one receiver object, and
 * the transmit state machine against a second implementation written as plain nested loops.
 */
#include "zb_mac_rx.h"
#include "zb_mac_tx.h"
#include "zbtest.h"

static zb_srcmatch_t match;
static const zb_mac_rx_cfg_t cfg = {.rx_on = true, .pan_id = 0x1062, .short_addr = 0x0000,
                                    .ext_addr = UINT64_C(0x00124B0001020304), .srcmatch = &match};

static zb_mac_verdict_t feed(zb_mac_rx_t *rx, const uint8_t *psdu, uint8_t len)
{
    zb_mac_rx_begin(rx, &cfg, len);
    for (unsigned i = 0; i < len; i++)
        zb_mac_rx_byte(rx, psdu[i]);
    return *zb_mac_rx_end(rx, true);
}

/* ---- receive ------------------------------------------------------------------------------ */

TEST(all_lengths_up_to_127_and_beyond)
{
    /* Unicast data: well formed from 9 header octets + FCS on. 128..255 cannot come from a PHR, but
     * must be harmless. */
    zb_srcmatch_init(&match);
    static uint8_t psdu[255] = {0x61, 0x88, 0xC7, 0x62, 0x10, 0x00, 0x00, 0x34, 0x12};
    memset(psdu + 9, 0xFF, sizeof psdu - 9);
    for (unsigned type = 1; type <= 3; type += 2)
        for (unsigned len = 0; len <= 255; len++) {
            zb_mac_rx_t rx;
            psdu[0] = (uint8_t)(0x60 | type);
            psdu[9] = 0x04;
            const zb_mac_verdict_t v = feed(&rx, psdu, (uint8_t)len);
            CHECK_EQ(v.accept, len >= 11 ? ZB_DECISION_YES : ZB_DECISION_NO);
            CHECK_EQ(v.ack, len >= 11 ? ZB_DECISION_YES : ZB_DECISION_NO);
            CHECK_EQ(v.fp, type == 3 && len >= 12);
            CHECK(!v.is_ack);
        }
}

TEST(five_octet_frames)
{
    /* All types and flag bits with no addresses: only beacons pass and only type 2 is an ACK. */
    for (unsigned lo = 0; lo < 256; lo++) {
        const uint8_t psdu[5] = {(uint8_t)lo, 0x00, 0x99, 0x12, 0x34};
        zb_mac_rx_t rx;
        const zb_mac_verdict_t v = feed(&rx, psdu, 5);
        CHECK_EQ(v.accept, (lo & 7) == 0 ? ZB_DECISION_YES : ZB_DECISION_NO);
        CHECK_EQ(v.ack, ZB_DECISION_NO);
        CHECK_EQ(v.is_ack, (lo & 7) == 2);
        CHECK_EQ(rx.hdr.seq, (lo & 7) < 4 ? 0x99 : 0);
    }
}

TEST(reused_receiver_equals_a_fresh_one)
{
    /* Frames cut off by ABORT, bad FCS or a new PHR, then the next one in the same object. */
    uint32_t seed = 77;
    zb_mac_rx_t used;
    memset(&used, 0xA5, sizeof used);
    for (unsigned round = 0; round < 50000; round++) {
        uint8_t psdu[127];
        const uint8_t len = (uint8_t)(zbtest_rand(&seed) % 128);
        for (unsigned i = 0; i < len; i++)
            psdu[i] = (uint8_t)(zbtest_rand(&seed) >> 9);
        if (round % 2 && len > 8)
            memcpy(psdu, (const uint8_t[]){0x63, 0x88, 1, 0x62, 0x10, 0, 0}, 7);
        const unsigned cut = zbtest_rand(&seed) % 3 ? len : zbtest_rand(&seed) % (len + 1u);
        zb_mac_rx_t fresh;
        zb_mac_rx_begin(&used, &cfg, len);
        zb_mac_rx_begin(&fresh, &cfg, len);
        unsigned bad = 0;
        for (unsigned i = 0; i < cut; i++)
            bad += zb_mac_rx_byte(&used, psdu[i]) != zb_mac_rx_byte(&fresh, psdu[i]);
        if (cut == len) {
            const zb_mac_verdict_t a = *zb_mac_rx_end(&used, round % 5 != 0);
            const zb_mac_verdict_t b = *zb_mac_rx_end(&fresh, round % 5 != 0);
            bad += a.accept != b.accept || a.ack != b.ack || a.fp != b.fp || a.is_ack != b.is_ack;
            bad += a.accept == ZB_DECISION_PENDING || a.ack == ZB_DECISION_PENDING || !a.fp_final;
        }
        bad += used.hdr.have != fresh.hdr.have || used.hdr.seq != fresh.hdr.seq;
        CHECK_EQ(bad, 0);
    }
}

/* ---- transmit: second implementation ------------------------------------------------------- */

/* The surroundings. Every answer depends only on (seed, how many questions so far), so that the
 * machine and the model get the same answers as long as they ask the same questions. */
typedef struct {
    uint32_t seed, now;
    unsigned p_busy, p_fault, p_ack; /* of 16 */
    char log[1u << 14];
    size_t n;
} world_t;

static void note(world_t *w, char what, uint32_t value)
{
    REQUIRE(w->n + 16 < sizeof w->log);
    w->n += (size_t)snprintf(w->log + w->n, sizeof w->log - w->n, "%c%x ", what, (unsigned)value);
}
static uint32_t ask(world_t *w) { return zbtest_rand(&w->seed) >> 5; }
static uint32_t ask_rng(void *ctx) { return ask(ctx); }

static void until(world_t *w, uint32_t at)
{
    note(w, 'W', at);
    w->now = at + ask(w) % 70; /* ticks come once per receive block */
}
static bool channel_clear(world_t *w)
{
    note(w, 'C', w->now);
    w->now += ask(w) % 200;
    return ask(w) % 16 >= w->p_busy;
}
static bool on_air(world_t *w, uint8_t len)
{
    note(w, 'T', w->now);
    w->now += 192 + 32u * (6u + len);
    return ask(w) % 16 >= w->p_fault;
}
/** Time after the frame's end at which our ACK is complete; 0 = never. */
static uint32_t ack_delay(world_t *w) { return ask(w) % 16 < w->p_ack ? 544 + ask(w) % 100 : 0; }

typedef struct {
    rcp_tx_status_t status;
    bool acked;
    unsigned attempts;
} outcome_t;

/** The transition table of zb_mac_tx.h, read as a program. */
static outcome_t model(world_t *w, const rcp_tx_request_t *q, uint32_t *ifs_end, bool *ifs)
{
    outcome_t o = {RCP_TX_ABORTED, false, 0};
    if (q->timed && (int32_t)(q->sfd_at_us - w->now) > 1000000)
        return o;
    if (*ifs && (int32_t)(*ifs_end - w->now) > 0)
        until(w, *ifs_end);
    *ifs = false;
    for (unsigned retry = 0; retry <= q->max_retries; retry++) {
        bool go = true;
        if (q->timed && retry == 0) {
            const uint32_t at = q->sfd_at_us - 352; /* preamble + SFD 160, lead 192 */
            if ((int32_t)(at - w->now) > 0)
                until(w, at);
            go = !q->csma || channel_clear(w);
        } else if (q->csma) {
            static const unsigned slots[] = {8, 16, 32, 32, 32, 32};
            go = false;
            for (unsigned nb = 0; nb <= q->max_backoffs && !go; nb++) {
                const uint32_t r = ask(w) % slots[nb];
                if (r)
                    until(w, w->now + r * 320);
                go = channel_clear(w);
            }
        }
        if (!go) {
            o.status = RCP_TX_CCA_FAILURE;
            continue;
        }
        if (!on_air(w, q->len)) {
            o.status = RCP_TX_FAILED;
            continue;
        }
        o.attempts++;
        o.status = RCP_TX_OK;
        if (!(q->psdu[0] & 0x20))
            return o;
        note(w, 'L', w->now + 864);
        const uint32_t d = ack_delay(w);
        if (d) {
            w->now += d;
            *ifs_end = w->now + (q->len > 18 ? 640 : 192);
            *ifs = true;
            o.acked = true;
            return o;
        }
        w->now += 864 + ask(w) % 70;
        o.status = RCP_TX_NO_ACK;
    }
    return o;
}

/** The same surroundings, driving the real machine. */
static outcome_t machine(world_t *w, zb_mac_tx_t *tx, const rcp_tx_request_t *q)
{
    zb_mac_tx_action_t a = zb_mac_tx_start(tx, q, w->now);
    for (unsigned guard = 0; a.kind != ZB_TX_DO_COMPLETE && guard < 1000; guard++) {
        zb_mac_tx_event_t ev = {.kind = ZB_TX_EV_TICK, .energy_dbm = -128};
        if (a.kind == ZB_TX_DO_WAIT) {
            until(w, a.at_us);
        } else if (a.kind == ZB_TX_DO_CCA) {
            ev.kind = ZB_TX_EV_CCA;
            ev.energy_dbm = channel_clear(w) ? -75 : -74; /* threshold is -75 */
        } else if (a.kind == ZB_TX_DO_TRANSMIT) {
            ev.kind = ZB_TX_EV_TX_DONE;
            ev.ok = on_air(w, q->len);
        } else {
            note(w, 'L', a.at_us);
            const uint32_t d = ack_delay(w);
            w->now += d ? d : 864 + ask(w) % 70;
            ev.kind = d ? ZB_TX_EV_ACK : ZB_TX_EV_TICK;
            ev.ack_seq = q->psdu[2];
        }
        ev.now_us = w->now;
        a = zb_mac_tx_event(tx, &ev);
    }
    CHECK_EQ(a.kind, ZB_TX_DO_COMPLETE);
    return (outcome_t){a.status, a.acked, a.attempts};
}

TEST(transmitter_equals_nested_loops)
{
    static zb_txq_t queue;
    static world_t a, b;
    uint32_t seed = 4242;
    unsigned seen[5] = {0};
    zb_txq_init(&queue);
    for (unsigned round = 0; round < 3000; round++) {
        a.seed = zbtest_rand(&seed);
        a.now = zbtest_rand(&seed);
        a.p_busy = zbtest_rand(&seed) % 17;
        a.p_fault = zbtest_rand(&seed) % 4;
        a.p_ack = zbtest_rand(&seed) % 17;
        a.n = 0;
        b = a;
        zb_mac_tx_t tx;
        zb_mac_tx_init(&tx, -75, ask_rng, &b);
        uint32_t ifs_end = 0;
        bool ifs = false;
        for (unsigned frame = 0; frame < 6; frame++) { /* back to back, through the queue */
            const uint32_t r = zbtest_rand(&seed);
            rcp_tx_request_t q = {
                .len = (r & 3) == 0 ? 5 : (r & 3) == 1 ? 127 : (uint8_t)(5 + (r >> 2) % 123),
                .psdu = {(uint8_t)(r >> 9), 0x88, (uint8_t)(r >> 17)},
                .channel = 11, .rx_channel_after = 26,
                .csma = (r >> 25) & 1,
                .max_backoffs = (uint8_t)(zbtest_rand(&seed) % 6),
                .max_retries = (uint8_t)(zbtest_rand(&seed) % 8),
                .timed = (r >> 26) % 4 == 0};
            q.sfd_at_us = a.now + zbtest_rand(&seed) % 1100000 - 50000;
            CHECK_EQ(zb_txq_push(&queue, &q), RCP_OK);
            const outcome_t want = model(&a, zb_txq_peek(&queue), &ifs_end, &ifs);
            const outcome_t got = machine(&b, &tx, zb_txq_peek(&queue));
            zb_txq_pop(&queue);
            const bool ok = want.status == got.status && want.acked == got.acked &&
                            want.attempts == got.attempts && a.now == b.now && a.seed == b.seed &&
                            strcmp(a.log, b.log) == 0;
            if (!ok)
                printf("round %u\n  want %d %u %s\n  got  %d %u %s\n", round, (int)want.status,
                       want.attempts, a.log, (int)got.status, got.attempts, b.log);
            REQUIRE(ok);
            seen[got.status]++;
            a.now = b.now = a.now + zbtest_rand(&seed) % 700; /* often inside the IFS */
        }
    }
    for (unsigned i = 0; i < 5; i++)
        CHECK(seen[i] > 50);
}

ZBTEST_MAIN()
