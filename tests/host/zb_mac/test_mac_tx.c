// SPDX-License-Identifier: AGPL-3.0-or-later
/* CSMA-CA / ACK-wait / retry state machine: complete traces with exact times. */
#include "zb_mac_tx.h"
#include "zbtest.h"

#define THRESHOLD (-75)
#define QUIET (-95)
#define LOUD (-60)
#define SEQ 0x5A

/* Random numbers given by the scenario; the count is checked. */
typedef struct {
    const uint32_t *value;
    unsigned used;
} script_t;
static uint32_t scripted(void *ctx)
{
    script_t *const s = ctx;
    return s->value[s->used++];
}

typedef enum { UNACKED, ACKED_0, ACKED_1 } reply_t; /* COMPLETE: acked, ack_fp */
typedef enum { TICK, TICK_RX, CCA, CCA_RX, SENT, FAULT, ACK, ACK_FP, ABORT, START } what_t;

/** One event and the action it must give. Times are relative to the start of the scenario. */
typedef struct {
    what_t what;
    uint32_t t;
    int arg; /**< CCA: dBm. ACK: sequence number. */
    zb_mac_tx_do_t want;
    uint32_t at; /**< Expected at_us for WAIT and LISTEN_ACK. */
    rcp_tx_status_t status;
    reply_t reply;
    uint8_t attempts;
} step_t;

#define WAIT(at_) ZB_TX_DO_WAIT, (at_), RCP_TX_OK, UNACKED
#define DO_CCA ZB_TX_DO_CCA, 0, RCP_TX_OK, UNACKED
#define SEND ZB_TX_DO_TRANSMIT, 0, RCP_TX_OK, UNACKED
#define LISTEN(at_) ZB_TX_DO_LISTEN_ACK, (at_), RCP_TX_OK, UNACKED
#define DONE(status_) ZB_TX_DO_COMPLETE, 0, (status_), UNACKED
#define ACKED ZB_TX_DO_COMPLETE, 0, RCP_TX_OK, ACKED_0
#define ACKED_PENDING ZB_TX_DO_COMPLETE, 0, RCP_TX_OK, ACKED_1
#define IDLE ZB_TX_DO_IDLE, 0, RCP_TX_OK, UNACKED

typedef struct {
    const char *name;
    uint8_t len, fcf0;
    bool csma;
    uint8_t backoffs, retries;
    bool timed;
    int32_t sfd_at; /**< Relative to the start. */
    uint32_t rng[24];
    unsigned rng_used;
    step_t step[40]; /**< Ends at the first all-zero entry after START. */
    int8_t threshold;
} scenario_t;

static void run(const scenario_t *s, uint32_t base)
{
    rcp_tx_request_t req = {.len = s->len ? s->len : 12,
                            .psdu = {s->fcf0 ? s->fcf0 : 0x61, 0x88, SEQ},
                            .csma = s->csma,
                            .max_backoffs = s->backoffs,
                            .max_retries = s->retries,
                            .timed = s->timed,
                            .sfd_at_us = base + (uint32_t)s->sfd_at};
    script_t rng = {s->rng, 0};
    zb_mac_tx_t tx;
    zb_mac_tx_init(&tx, s->threshold ? s->threshold : THRESHOLD, scripted, &rng);
    CHECK_EQ(zb_mac_tx_current(&tx).kind, ZB_TX_DO_IDLE);

    for (unsigned i = 0; i < 40; i++) {
        const step_t *const e = &s->step[i];
        if (e->what == TICK && e->t == 0 && e->want == ZB_TX_DO_IDLE)
            break;
        const uint32_t now = base + e->t;
        zb_mac_tx_action_t a;
        if (e->what == START) {
            a = zb_mac_tx_start(&tx, &req, now);
        } else {
            zb_mac_tx_event_t ev = {.now_us = now, .energy_dbm = INT8_MAX, .carrier = false};
            switch (e->what) {
            case TICK_RX:
                ev.carrier = true;
                __attribute__((fallthrough));
            case TICK:
                ev.kind = ZB_TX_EV_TICK;
                break;
            case CCA_RX:
                ev.carrier = true;
                __attribute__((fallthrough));
            case CCA:
                ev.kind = ZB_TX_EV_CCA;
                ev.energy_dbm = (int8_t)e->arg;
                break;
            case SENT:
            case FAULT:
                ev.kind = ZB_TX_EV_TX_DONE;
                ev.ok = e->what == SENT;
                break;
            case ACK_FP:
            case ACK:
                ev.kind = ZB_TX_EV_ACK;
                ev.ack_seq = (uint8_t)e->arg;
                ev.ack_fp = e->what == ACK_FP;
                break;
            case ABORT:
            case START: /* handled above */
            default:
                ev.kind = ZB_TX_EV_ABORT;
            }
            a = zb_mac_tx_event(&tx, &ev);
        }
        const bool timed_action = e->want == ZB_TX_DO_WAIT || e->want == ZB_TX_DO_LISTEN_ACK;
        const bool ok = a.kind == e->want && (!timed_action || a.at_us - base == e->at) &&
                        a.status == e->status && a.attempts == e->attempts &&
                        a.acked == (e->reply != UNACKED) && a.ack_fp == (e->reply == ACKED_1);
        if (!ok)
            printf("%s, base %08x, step %u: got kind %d at +%d status %d attempts %u acked %d\n",
                   s->name, (unsigned)base, i, (int)a.kind, (int)(a.at_us - base), (int)a.status,
                   a.attempts, a.acked);
        REQUIRE(ok);
        /* current() repeats the action, except that COMPLETE is given once only. */
        const zb_mac_tx_action_t c = zb_mac_tx_current(&tx);
        CHECK_EQ(c.kind, a.kind == ZB_TX_DO_COMPLETE ? ZB_TX_DO_IDLE : a.kind);
        if (timed_action)
            CHECK_EQ(c.at_us, a.at_us);
    }
    if (rng.used != s->rng_used)
        printf("%s: %u random numbers\n", s->name, rng.used);
    CHECK_EQ(rng.used, s->rng_used);
}

static void run_all(const scenario_t *s, size_t n)
{
    /* The clock wraps, or changes sign, at different points of the traces. */
    static const uint32_t base[] = {0,          1000,       0xFFFFFFFF, 0xFFFFFFF0,
                                    0xFFFFFE00, 0xFFFFF000, 0xFFFF0000, 0x7FFFFFFF,
                                    0x7FFFFE00, 0x7FFFF000, 0x80000000};
    for (size_t i = 0; i < n; i++)
        for (size_t b = 0; b < sizeof base / sizeof base[0]; b++)
            run(&s[i], base[b]);
}
#define RUN(table) run_all(table, sizeof(table) / sizeof(table)[0])

TEST(csma)
{
    static const scenario_t t[] = {
        {.name = "clear at the first look, ACK in time",
         .csma = true, .backoffs = 4, .retries = 3, .rng = {5}, .rng_used = 1,
         .step = {{START, 0, 0, WAIT(1600), 0},
                  {TICK, 0, 0, WAIT(1600), 0},
                  {TICK, 1599, 0, WAIT(1600), 0},
                  {TICK, 1600, 0, DO_CCA, 0},
                  {CCA, 1610, QUIET, SEND, 0},
                  {SENT, 2400, 0, LISTEN(3264), 1},
                  {TICK, 2464, 0, LISTEN(3264), 1},
                  {TICK_RX, 2800, 0, LISTEN(3264), 1},
                  {ACK_FP, 2944, SEQ, ACKED_PENDING, 1},
                  {TICK, 3000, 0, IDLE, 0}}},
        {.name = "zero slots: CCA at once; no ACK requested",
         .fcf0 = 0x41, .csma = true, .backoffs = 4, .retries = 3, .rng = {8}, .rng_used = 1,
         .step = {{START, 0, 0, DO_CCA, 0},
                  {CCA, 5, THRESHOLD, SEND, 0}, /* equal to the threshold is clear */
                  {SENT, 700, 0, DONE(RCP_TX_OK), 1}}},
        {.name = "busy, then clear; exponent grows",
         .csma = true, .backoffs = 4, .retries = 0, .rng = {7, 15, 31, 63}, .rng_used = 4,
         .step = {{START, 0, 0, WAIT(2240), 0},
                  {TICK, 2240, 0, DO_CCA, 0},
                  {CCA, 2250, THRESHOLD + 1, WAIT(2250 + 15 * 320), 0},
                  {TICK, 7050, 0, DO_CCA, 0},
                  {CCA_RX, 7060, QUIET, WAIT(7060 + 31 * 320), 0}, /* carrier counts as busy */
                  {TICK, 16980, 0, DO_CCA, 0},
                  {CCA, 17000, LOUD, WAIT(17000 + 31 * 320), 0},   /* exponent stops at 5 */
                  {TICK, 26920, 0, DO_CCA, 0},
                  {CCA, 26930, QUIET, SEND, 0},
                  {SENT, 28000, 0, LISTEN(28864), 1},
                  {ACK, 28544, SEQ, ACKED, 1}}},
        {.name = "backoffs exhausted, no retry",
         .csma = true, .backoffs = 2, .retries = 0, .rng = {1, 1, 1}, .rng_used = 3,
         .step = {{START, 0, 0, WAIT(320), 0},
                  {TICK, 320, 0, DO_CCA, 0},
                  {CCA, 330, LOUD, WAIT(650), 0},
                  {TICK, 650, 0, DO_CCA, 0},
                  {CCA, 660, LOUD, WAIT(980), 0},
                  {TICK, 980, 0, DO_CCA, 0},
                  {CCA, 990, LOUD, DONE(RCP_TX_CCA_FAILURE), 0},
                  {ABORT, 1000, 0, IDLE, 0}}},
        {.name = "no extra backoff allowed: still one random wait",
         .csma = true, .backoffs = 0, .retries = 0, .rng = {2}, .rng_used = 1,
         .step = {{START, 0, 0, WAIT(640), 0},
                  {TICK, 640, 0, DO_CCA, 0},
                  {CCA, 650, LOUD, DONE(RCP_TX_CCA_FAILURE), 0}}},
        {.name = "zoh on a busy channel: 1 backoff, 4 retries, exponent restarts",
         .csma = true, .backoffs = 1, .retries = 4,
         .rng = {15, 31, 15, 31, 15, 31, 15, 31, 15, 31}, .rng_used = 10,
         .step = {{START, 0, 0, WAIT(2240), 0},
                  {TICK, 2240, 0, DO_CCA, 0},
                  {CCA, 2240, LOUD, WAIT(7040), 0},
                  {TICK, 7040, 0, DO_CCA, 0},
                  {CCA, 7040, LOUD, WAIT(9280), 0},
                  {TICK, 9280, 0, DO_CCA, 0},
                  {CCA, 9280, LOUD, WAIT(14080), 0},
                  {TICK, 14080, 0, DO_CCA, 0},
                  {CCA, 14080, LOUD, WAIT(16320), 0},
                  {TICK, 16320, 0, DO_CCA, 0},
                  {CCA, 16320, LOUD, WAIT(21120), 0},
                  {TICK, 21120, 0, DO_CCA, 0},
                  {CCA, 21120, LOUD, WAIT(23360), 0},
                  {TICK, 23360, 0, DO_CCA, 0},
                  {CCA, 23360, LOUD, WAIT(28160), 0},
                  {TICK, 28160, 0, DO_CCA, 0},
                  {CCA, 28160, LOUD, WAIT(30400), 0},
                  {TICK, 30400, 0, DO_CCA, 0},
                  {CCA, 30400, LOUD, WAIT(35200), 0},
                  {TICK, 35200, 0, DO_CCA, 0},
                  {CCA, 35200, LOUD, DONE(RCP_TX_CCA_FAILURE), 0}}},
        {.name = "threshold -128 turns the energy test off, not the carrier test",
         .csma = true, .backoffs = 1, .retries = 0, .rng = {0, 0}, .rng_used = 2,
         .threshold = INT8_MIN,
         .step = {{START, 0, 0, DO_CCA, 0},
                  {CCA_RX, 5, QUIET, DO_CCA, 0},
                  {CCA, 10, 20, SEND, 0},
                  {ABORT, 11, 0, DONE(RCP_TX_ABORTED), 0}}},
    };
    RUN(t);
}

TEST(acknowledgement)
{
    static const scenario_t t[] = {
        {.name = "no CSMA: every attempt at once; NO_ACK after 1 + 2",
         .retries = 2,
         .step = {{START, 0, 0, SEND, 0},
                  {TICK, 10, 0, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {TICK, 1863, 0, LISTEN(1864), 1},
                  {TICK, 1864, 0, SEND, 1},
                  {SENT, 3000, 0, LISTEN(3864), 2},
                  {TICK, 3900, 0, SEND, 2},
                  {SENT, 5000, 0, LISTEN(5864), 3},
                  {TICK, 5864, 0, DONE(RCP_TX_NO_ACK), 3}}},
        {.name = "retry backs off again from the smallest exponent",
         .csma = true, .backoffs = 4, .retries = 1, .rng = {0, 15, 15, 0}, .rng_used = 4,
         .step = {{START, 0, 0, DO_CCA, 0},
                  {CCA, 0, LOUD, WAIT(4800), 0},
                  {TICK, 4800, 0, DO_CCA, 0},
                  {CCA, 4800, QUIET, SEND, 0},
                  {SENT, 6000, 0, LISTEN(6864), 1},
                  {TICK, 6900, 0, WAIT(6900 + 7 * 320), 1},
                  {TICK, 9140, 0, DO_CCA, 1},
                  {CCA, 9150, LOUD, DO_CCA, 1},
                  {CCA, 9160, QUIET, SEND, 1},
                  {SENT, 10000, 0, LISTEN(10864), 2},
                  {ACK, 10544, SEQ, ACKED, 2}}},
        {.name = "last attempt decides: NO_ACK, then CCA_FAILURE",
         .csma = true, .backoffs = 0, .retries = 1, .rng = {0, 0}, .rng_used = 2,
         .step = {{START, 0, 0, DO_CCA, 0},
                  {CCA, 0, QUIET, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {TICK, 1864, 0, DO_CCA, 1},
                  {CCA, 1870, LOUD, DONE(RCP_TX_CCA_FAILURE), 1}}},
        {.name = "wrong sequence number ignored",
         .retries = 0,
         .step = {{START, 0, 0, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {ACK_FP, 1544, SEQ + 1, LISTEN(1864), 1},
                  {ACK, 1600, SEQ - 1, LISTEN(1864), 1},
                  {TICK, 1864, 0, DONE(RCP_TX_NO_ACK), 1}}},
        {.name = "wrong, then right",
         .retries = 0,
         .step = {{START, 0, 0, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {ACK_FP, 1544, SEQ ^ 0x80, LISTEN(1864), 1},
                  {ACK, 1700, SEQ, ACKED, 1}}},
        {.name = "late ACK, carrier at the deadline",
         .retries = 0,
         .step = {{START, 0, 0, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {TICK_RX, 1870, 0, LISTEN(1864), 1},
                  {TICK_RX, 2263, 0, LISTEN(1864), 1},
                  {ACK, 2264, SEQ, ACKED, 1}}},
        {.name = "carrier for too long",
         .retries = 0,
         .step = {{START, 0, 0, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {TICK_RX, 2263, 0, LISTEN(1864), 1},
                  {TICK_RX, 2264, 0, DONE(RCP_TX_NO_ACK), 1}}},
        {.name = "carrier ends without our ACK",
         .retries = 0,
         .step = {{START, 0, 0, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {TICK_RX, 1900, 0, LISTEN(1864), 1},
                  {TICK, 1964, 0, DONE(RCP_TX_NO_ACK), 1}}},
        {.name = "ACK after completion is not ours any more",
         .retries = 0,
         .step = {{START, 0, 0, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {TICK, 1864, 0, DONE(RCP_TX_NO_ACK), 1},
                  {ACK, 1900, SEQ, IDLE, 0}}},
        {.name = "radio faults use retries but are no attempts on air",
         .retries = 1,
         .step = {{START, 0, 0, SEND, 0},
                  {FAULT, 100, 0, SEND, 0},
                  {FAULT, 200, 0, DONE(RCP_TX_FAILED), 0}}},
    };
    RUN(t);
}

TEST(timed)
{
    static const scenario_t t[] = {
        {.name = "timed, no CSMA", .timed = true, .sfd_at = 5000,
         .step = {{START, 0, 0, WAIT(5000 - 160 - 192), 0},
                  {TICK, 4647, 0, WAIT(4648), 0},
                  {TICK, 4648, 0, SEND, 0},
                  {SENT, 6000, 0, LISTEN(6864), 1},
                  {ACK, 6500, SEQ, ACKED, 1}}},
        {.name = "timed with CSMA: one CCA, no backoff",
         .csma = true, .backoffs = 4, .timed = true, .sfd_at = 5000,
         .step = {{START, 0, 0, WAIT(4648), 0},
                  {TICK, 4648, 0, DO_CCA, 0},
                  {CCA, 4650, QUIET, SEND, 0},
                  {ABORT, 4651, 0, DONE(RCP_TX_ABORTED), 0}}},
        {.name = "timed and busy: no second look",
         .csma = true, .backoffs = 4, .timed = true, .sfd_at = 5000,
         .step = {{START, 0, 0, WAIT(4648), 0},
                  {TICK, 4648, 0, DO_CCA, 0},
                  {CCA, 4650, LOUD, DONE(RCP_TX_CCA_FAILURE), 0}}},
        {.name = "timed and busy, the retry is not timed",
         .csma = true, .backoffs = 1, .retries = 1, .timed = true, .sfd_at = 5000,
         .rng = {3, 1}, .rng_used = 2,
         .step = {{START, 0, 0, WAIT(4648), 0},
                  {TICK, 4648, 0, DO_CCA, 0},
                  {CCA, 4650, LOUD, WAIT(5610), 0},
                  {TICK, 5610, 0, DO_CCA, 0},
                  {CCA, 5610, LOUD, WAIT(5930), 0},
                  {TICK, 5930, 0, DO_CCA, 0},
                  {CCA, 5930, LOUD, DONE(RCP_TX_CCA_FAILURE), 0}}},
        {.name = "already past", .timed = true, .sfd_at = -100,
         .step = {{START, 0, 0, SEND, 0}, {ABORT, 1, 0, DONE(RCP_TX_ABORTED), 0}}},
        {.name = "inside the lead", .timed = true, .sfd_at = 352,
         .step = {{START, 0, 0, SEND, 0}, {ABORT, 1, 0, DONE(RCP_TX_ABORTED), 0}}},
        {.name = "just outside the lead", .timed = true, .sfd_at = 353,
         .step = {{START, 0, 0, WAIT(1), 0}, {TICK, 1, 0, SEND, 0},
                  {ABORT, 2, 0, DONE(RCP_TX_ABORTED), 0}}},
        {.name = "exactly 1 s ahead", .timed = true, .sfd_at = 1000000,
         .step = {{START, 0, 0, WAIT(999648), 0}, {TICK, 999648, 0, SEND, 0},
                  {ABORT, 999649, 0, DONE(RCP_TX_ABORTED), 0}}},
        {.name = "more than 1 s ahead", .timed = true, .sfd_at = 1000001, .retries = 7,
         .step = {{START, 0, 0, DONE(RCP_TX_ABORTED), 0}, {TICK, 1, 0, IDLE, 0}}},
    };
    RUN(t);
}

TEST(interframe_space)
{
    static const scenario_t t[] = {
        {.name = "short frame: 192 us after its ACK, then the backoff",
         .len = 18, .csma = true, .rng = {0, 2}, .rng_used = 2,
         .step = {{START, 0, 0, DO_CCA, 0},
                  {CCA, 0, QUIET, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {ACK, 1544, SEQ, ACKED, 1},
                  {START, 1600, 0, WAIT(1736), 0},
                  {TICK, 1735, 0, WAIT(1736), 0},
                  {TICK, 1740, 0, WAIT(1740 + 640), 0},
                  {ABORT, 1800, 0, DONE(RCP_TX_ABORTED), 0}}},
        {.name = "long frame: 640 us; an abort does not shorten it",
         .len = 19,
         .step = {{START, 0, 0, SEND, 0},
                  {SENT, 1000, 0, LISTEN(1864), 1},
                  {ACK, 1544, SEQ, ACKED, 1},
                  {START, 1544, 0, WAIT(2184), 0},
                  {ABORT, 1600, 0, DONE(RCP_TX_ABORTED), 0},
                  {START, 1700, 0, WAIT(2184), 0},
                  {TICK, 2184, 0, SEND, 0},
                  {ABORT, 2200, 0, DONE(RCP_TX_ABORTED), 0},
                  {START, 2184, 0, SEND, 0}}},
        {.name = "nothing after an unacknowledged frame",
         .len = 40, .fcf0 = 0x41,
         .step = {{START, 0, 0, SEND, 0},
                  {SENT, 1000, 0, DONE(RCP_TX_OK), 1},
                  {START, 1000, 0, SEND, 0}}},
    };
    RUN(t);
}

TEST(interframe_space_before_a_timed_frame)
{
    static const struct {
        uint32_t sfd_at, wait2; /* wait2: second wait, 0 = none */
    } t[] = {{3000, 3000 - 352}, {2600, 2600 - 352}, {2536, 0}, {2000, 0}, {100, 0}};
    for (uint32_t base = 0; base != 0xFFFFF800u * 2; base += 0xFFFFF800u)
        for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
            const rcp_tx_request_t first = {.len = 40, .psdu = {0x61, 0x88, SEQ}};
            const rcp_tx_request_t second = {.len = 40, .timed = true,
                                             .sfd_at_us = base + t[i].sfd_at};
            zb_mac_tx_t tx;
            zb_mac_tx_init(&tx, THRESHOLD, scripted, NULL);
            zb_mac_tx_start(&tx, &first, base);
            zb_mac_tx_event(&tx, &(zb_mac_tx_event_t){.kind = ZB_TX_EV_TX_DONE,
                                                      .now_us = base + 1000, .ok = true});
            const zb_mac_tx_event_t ack = {.kind = ZB_TX_EV_ACK, .now_us = base + 1544,
                                           .ack_seq = SEQ};
            CHECK_EQ(zb_mac_tx_event(&tx, &ack).status, RCP_TX_OK);
            zb_mac_tx_action_t a = zb_mac_tx_start(&tx, &second, base + 1600);
            CHECK(a.kind == ZB_TX_DO_WAIT && a.at_us == base + 1544 + ZB_IFS_LONG_US);
            zb_mac_tx_event_t tick = {.kind = ZB_TX_EV_TICK, .now_us = a.at_us};
            a = zb_mac_tx_event(&tx, &tick);
            if (t[i].wait2) {
                CHECK(a.kind == ZB_TX_DO_WAIT && a.at_us == base + t[i].wait2);
                tick.now_us = a.at_us;
                a = zb_mac_tx_event(&tx, &tick);
            }
            CHECK_EQ(a.kind, ZB_TX_DO_TRANSMIT);
        }
}

TEST(unexpected_events_change_nothing)
{
    static const uint32_t ones[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    const rcp_tx_request_t req = {.len = 12, .psdu = {0x61, 0x88, SEQ}, .csma = true,
                                  .max_backoffs = 1, .max_retries = 1};
    /* Events that drive the machine into WAIT, CCA, TRANSMIT, LISTEN_ACK. */
    static const zb_mac_tx_event_t path[] = {
        {.kind = ZB_TX_EV_TICK, .now_us = 320},
        {.kind = ZB_TX_EV_CCA, .now_us = 320, .energy_dbm = QUIET},
        {.kind = ZB_TX_EV_TX_DONE, .now_us = 1000, .ok = true},
    };
    static const zb_mac_tx_do_t state[] = {ZB_TX_DO_WAIT, ZB_TX_DO_CCA, ZB_TX_DO_TRANSMIT,
                                           ZB_TX_DO_LISTEN_ACK};
    static const zb_mac_tx_ev_kind_t fits[] = {ZB_TX_EV_TICK, ZB_TX_EV_CCA, ZB_TX_EV_TX_DONE,
                                               ZB_TX_EV_ACK};
    for (unsigned depth = 0; depth < 4; depth++) {
        script_t rng = {ones, 0};
        zb_mac_tx_t tx;
        zb_mac_tx_init(&tx, THRESHOLD, scripted, &rng);
        zb_mac_tx_action_t a = zb_mac_tx_start(&tx, &req, 0);
        for (unsigned i = 0; i < depth; i++)
            a = zb_mac_tx_event(&tx, &path[i]);
        REQUIRE(a.kind == state[depth]);
        const unsigned used = rng.used;
        for (int k = ZB_TX_EV_TICK; k <= ZB_TX_EV_ACK; k++) {
            if (k == (int)fits[depth])
                continue;
            /* An early tick; everything else with values that would matter elsewhere. */
            const zb_mac_tx_event_t ev = {.kind = (zb_mac_tx_ev_kind_t)k, .now_us = 10, .ok = true,
                                          .carrier = true, .ack_seq = SEQ, .energy_dbm = LOUD};
            const zb_mac_tx_action_t b = zb_mac_tx_event(&tx, &ev);
            CHECK(b.kind == a.kind && b.at_us == a.at_us && b.attempts == a.attempts);
        }
        CHECK_EQ(rng.used, used);
        const zb_mac_tx_event_t abort_ev = {.kind = ZB_TX_EV_ABORT, .now_us = 2000};
        a = zb_mac_tx_event(&tx, &abort_ev);
        CHECK(a.kind == ZB_TX_DO_COMPLETE && a.status == RCP_TX_ABORTED && !a.acked);
        CHECK_EQ(a.attempts, depth == 3);
        CHECK_EQ(zb_mac_tx_event(&tx, &abort_ev).kind, ZB_TX_DO_IDLE);
    }
}

TEST(threshold_is_read_at_each_cca)
{
    static const uint32_t zero[4];
    script_t rng = {zero, 0};
    const rcp_tx_request_t req = {.len = 12, .csma = true, .max_backoffs = 5};
    zb_mac_tx_t tx;
    zb_mac_tx_init(&tx, -90, scripted, &rng);
    zb_mac_tx_start(&tx, &req, 0);
    const zb_mac_tx_event_t cca = {.kind = ZB_TX_EV_CCA, .energy_dbm = -80};
    CHECK_EQ(zb_mac_tx_event(&tx, &cca).kind, ZB_TX_DO_CCA);
    tx.cca_threshold_dbm = -70;
    CHECK_EQ(zb_mac_tx_event(&tx, &cca).kind, ZB_TX_DO_TRANSMIT);
}

/* ---- limits, for every permitted setting --------------------------------------------------- */

static uint32_t largest(void *ctx)
{
    ++*(unsigned *)ctx;
    return UINT32_MAX;
}

/** Drive one frame like a radio would. Returns the time it took. */
static uint32_t drive(const rcp_tx_request_t *req, bool busy, unsigned *ccas, unsigned *waits,
                      zb_mac_tx_action_t *end)
{
    zb_mac_tx_t tx;
    uint32_t now = 0xFFFF0000;
    zb_mac_tx_init(&tx, THRESHOLD, largest, waits);
    zb_mac_tx_action_t a = zb_mac_tx_start(&tx, req, now);
    while (a.kind != ZB_TX_DO_COMPLETE) {
        zb_mac_tx_event_t ev = {.ok = true, .energy_dbm = busy ? LOUD : QUIET};
        switch (a.kind) {
        case ZB_TX_DO_CCA:
            ev.kind = ZB_TX_EV_CCA;
            ++*ccas;
            break;
        case ZB_TX_DO_TRANSMIT:
            ev.kind = ZB_TX_EV_TX_DONE;
            now += 192 + ZB_PPDU_US(req->len);
            break;
        case ZB_TX_DO_IDLE:
        case ZB_TX_DO_WAIT:
        case ZB_TX_DO_LISTEN_ACK:
        case ZB_TX_DO_COMPLETE:
        default:
            ev.kind = ZB_TX_EV_TICK;
            now = a.at_us;
        }
        ev.now_us = now;
        a = zb_mac_tx_event(&tx, &ev);
    }
    *end = a;
    return now - 0xFFFF0000;
}

TEST(per_frame_limits)
{
    for (uint8_t retries = 0; retries <= RCP_TX_MAX_RETRIES; retries++)
        for (uint8_t backoffs = 0; backoffs <= RCP_TX_MAX_BACKOFFS; backoffs++) {
            const rcp_tx_request_t req = {.len = 127, .psdu = {0x61, 0x88, SEQ}, .csma = true,
                                          .max_backoffs = backoffs, .max_retries = retries};
            unsigned ccas = 0, waits = 0;
            zb_mac_tx_action_t end;
            drive(&req, true, &ccas, &waits, &end);
            CHECK_EQ(end.status, RCP_TX_CCA_FAILURE);
            CHECK_EQ(end.attempts, 0);
            CHECK_EQ(ccas, (retries + 1) * (backoffs + 1));
            CHECK_EQ(waits, ccas);
            ccas = waits = 0;
            drive(&req, false, &ccas, &waits, &end);
            CHECK_EQ(end.status, RCP_TX_NO_ACK);
            CHECK_EQ(end.attempts, retries + 1);
            CHECK_EQ(ccas, retries + 1);
        }
}

/* ---- fuzz ------------------------------------------------------------------------------- */

static uint32_t xorshift(void *ctx) { return zbtest_rand(ctx); }

TEST(fuzz_events)
{
    uint32_t seed = 0xC0FFEE;
    unsigned done[5] = {0};
    for (unsigned round = 0; round < 30000; round++) {
        const uint32_t r = zbtest_rand(&seed);
        const rcp_tx_request_t req = {.len = (uint8_t)(5 + r % 123),
                                      .psdu = {(uint8_t)(r >> 8), 0x88, SEQ},
                                      .csma = r & 0x10000,
                                      .max_backoffs = (uint8_t)((r >> 17) % 6),
                                      .max_retries = (uint8_t)((r >> 20) % 8),
                                      .timed = (r >> 28) == 0,
                                      .sfd_at_us = zbtest_rand(&seed)};
        zb_mac_tx_t tx;
        zb_mac_tx_init(&tx, THRESHOLD, xorshift, &seed);
        uint32_t now = zbtest_rand(&seed);
        zb_mac_tx_action_t a = zb_mac_tx_start(&tx, &req, now);
        uint8_t attempts = 0;
        unsigned steps = 0;
        while (a.kind != ZB_TX_DO_COMPLETE && ++steps < 20000) {
            const uint32_t x = zbtest_rand(&seed);
            now += x % 300;
            const zb_mac_tx_event_t ev = {
                .kind = (zb_mac_tx_ev_kind_t)((x >> 9) % 4), /* ABORT rarely, below */
                .now_us = now,
                .carrier = (x >> 12) % 4 == 0,
                .energy_dbm = (int8_t)(x >> 14),
                .ok = (x >> 22) % 8 != 0,
                .ack_seq = (x >> 25) % 8 ? 0 : SEQ,
                .ack_fp = x >> 31};
            const zb_mac_tx_event_t stop = {.kind = ZB_TX_EV_ABORT, .now_us = now};
            const zb_mac_tx_do_t was = a.kind;
            const bool abort_now = (x >> 28) == 7 && round % 4 == 0;
            a = zb_mac_tx_event(&tx, abort_now ? &stop : &ev);
            CHECK(a.kind >= ZB_TX_DO_WAIT && a.kind <= ZB_TX_DO_COMPLETE);
            CHECK(a.attempts - attempts == 0 || (a.attempts - attempts == 1 &&
                  was == ZB_TX_DO_TRANSMIT && ev.kind == ZB_TX_EV_TX_DONE && ev.ok));
            attempts = a.attempts;
            CHECK(attempts <= req.max_retries + 1);
            if (a.kind == ZB_TX_DO_WAIT && !req.timed)
                CHECK((int32_t)(a.at_us - now) <= 31 * 320);
        }
        REQUIRE(a.kind == ZB_TX_DO_COMPLETE);
        CHECK(a.acked ? a.status == RCP_TX_OK && (req.psdu[0] & 0x20) : true);
        CHECK(a.status != RCP_TX_OK || a.acked || !(req.psdu[0] & 0x20));
        done[a.status]++;
        CHECK_EQ(zb_mac_tx_current(&tx).kind, ZB_TX_DO_IDLE);
    }
    TRACE("ok %u, no ack %u, cca %u, aborted %u, failed %u\n", done[0], done[1], done[2], done[3],
          done[4]);
    for (unsigned i = 0; i < 5; i++)
        CHECK(done[i] > 100);
}

TEST(worst_case_duration)
{
    /* 7 retries, 5 backoffs, longest frame: the limit promised in zb_mac_tx.h and rcp_radio.h.
     * Longest waits: 7+15+31+31+31+31 slots per attempt, the last CCA clear, never an ACK. */
    static const uint32_t max[48] = {
        31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31,
        31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31};
    script_t rng = {max, 0};
    const rcp_tx_request_t req = {.len = 127, .psdu = {0x61, 0x88, SEQ}, .csma = true,
                                  .max_backoffs = 5, .max_retries = 7};
    zb_mac_tx_t tx;
    zb_mac_tx_init(&tx, THRESHOLD, scripted, &rng);
    uint32_t now = 0;
    zb_mac_tx_action_t a = zb_mac_tx_start(&tx, &req, now);
    for (unsigned cca = 0; a.kind != ZB_TX_DO_COMPLETE;) {
        zb_mac_tx_event_t ev = {.ok = true, .carrier = true};
        if (a.kind == ZB_TX_DO_WAIT) {
            now = a.at_us;
            ev.kind = ZB_TX_EV_TICK;
        } else if (a.kind == ZB_TX_DO_CCA) {
            ev.kind = ZB_TX_EV_CCA;
            ev.carrier = ++cca % 6 != 0;
            ev.energy_dbm = QUIET;
        } else if (a.kind == ZB_TX_DO_TRANSMIT) {
            now += 192 + ZB_PPDU_US(127);
            ev.kind = ZB_TX_EV_TX_DONE;
        } else {
            now = a.at_us + ZB_ACK_EXTEND_US;
            ev.kind = ZB_TX_EV_TICK;
        }
        ev.now_us = now;
        a = zb_mac_tx_event(&tx, &ev);
    }
    CHECK_EQ(a.status, RCP_TX_NO_ACK);
    CHECK_EQ(a.attempts, 8);
    CHECK_EQ(rng.used, 48);
    CHECK_EQ(now, 8 * (146 * 320 + 192 + 4256 + 864 + 400));
    CHECK(now < 500000);
    TRACE("worst case %u us\n", (unsigned)now);
}

/* ---- retry gap ------------------------------------------------------------------------------ */

typedef struct {
    zb_mac_tx_t tx;
    script_t rng;
    rcp_tx_request_t req;
    uint32_t base;
} gap_t;

static void gap_start(gap_t *g, uint32_t base, uint16_t gap, const uint32_t *rng, bool csma)
{
    *g = (gap_t){.rng = {rng, 0}, .base = base,
                 .req = {.len = 40, .psdu = {0x61, 0x88, SEQ}, .csma = csma, .max_backoffs = 1,
                         .max_retries = 3}};
    zb_mac_tx_init(&g->tx, THRESHOLD, scripted, &g->rng);
    CHECK_EQ(g->tx.retry_gap_us, 0); /* the standard unless the driver asks for more */
    g->tx.retry_gap_us = gap;
}

/** One event at base + t; the action must be `want`, for WAIT and LISTEN_ACK at base + at. */
static zb_mac_tx_action_t gap_step(gap_t *g, zb_mac_tx_event_t ev, uint32_t t, zb_mac_tx_do_t want,
                                   uint32_t at)
{
    ev.now_us = g->base + t;
    const zb_mac_tx_action_t a = zb_mac_tx_event(&g->tx, &ev);
    if (a.kind != want || ((want == ZB_TX_DO_WAIT || want == ZB_TX_DO_LISTEN_ACK) &&
                           a.at_us - g->base != at))
        printf("base %08x, event %d at %u: got kind %d at +%d\n", (unsigned)g->base,
               (int)ev.kind, (unsigned)t, (int)a.kind, (int)(a.at_us - g->base));
    CHECK_EQ(a.kind, want);
    if (want == ZB_TX_DO_WAIT || want == ZB_TX_DO_LISTEN_ACK)
        CHECK_EQ(a.at_us - g->base, at);
    return a;
}
#define EV_TICK ((zb_mac_tx_event_t){.kind = ZB_TX_EV_TICK})
#define EV_CLEAR ((zb_mac_tx_event_t){.kind = ZB_TX_EV_CCA, .energy_dbm = QUIET})
#define EV_BUSY ((zb_mac_tx_event_t){.kind = ZB_TX_EV_CCA, .energy_dbm = LOUD})
#define EV_SENT ((zb_mac_tx_event_t){.kind = ZB_TX_EV_TX_DONE, .ok = true})
#define EV_FAULT ((zb_mac_tx_event_t){.kind = ZB_TX_EV_TX_DONE})
#define EV_ACK ((zb_mac_tx_event_t){.kind = ZB_TX_EV_ACK, .ack_seq = SEQ})
#define EV_ABORT ((zb_mac_tx_event_t){.kind = ZB_TX_EV_ABORT})

static const uint32_t gap_bases[] = {0, 0xFFFFFFFF, 0xFFFFF000, 0xFFFFE000, 0x7FFFF000, 0x7FFFE000};

TEST(retry_gap_only_after_a_missing_ack)
{
    static const uint32_t rng[] = {2, 3, 1, 5, 0, 1, 1};
    static const uint16_t gaps[] = {0, 1, 1500, 3000, ZB_RETRY_GAP_MAX_US};
    for (size_t b = 0; b < sizeof gap_bases / sizeof gap_bases[0]; b++)
        for (size_t k = 0; k < sizeof gaps / sizeof gaps[0]; k++) {
            const uint32_t G = gaps[k];
            gap_t g;
            gap_start(&g, gap_bases[b], gaps[k], rng, true);
            /* first attempt: no gap */
            const zb_mac_tx_action_t a = zb_mac_tx_start(&g.tx, &g.req, g.base);
            CHECK(a.kind == ZB_TX_DO_WAIT && a.at_us == g.base + 640);
            gap_step(&g, EV_TICK, 640, ZB_TX_DO_CCA, 0);
            /* busy: neither the second backoff nor the retry after CCA failure has one */
            gap_step(&g, EV_BUSY, 650, ZB_TX_DO_WAIT, 650 + 3 * 320);
            gap_step(&g, EV_TICK, 1610, ZB_TX_DO_CCA, 0);
            gap_step(&g, EV_BUSY, 1620, ZB_TX_DO_WAIT, 1620 + 320);
            CHECK_EQ(g.tx.retries, 1);
            gap_step(&g, EV_TICK, 1940, ZB_TX_DO_CCA, 0);
            gap_step(&g, EV_CLEAR, 1950, ZB_TX_DO_TRANSMIT, 0);
            /* no ACK: gap and backoff in one wait, one random number */
            gap_step(&g, EV_SENT, 3000, ZB_TX_DO_LISTEN_ACK, 3864);
            CHECK_EQ(g.rng.used, 3);
            const uint32_t t = 3900 + G + 5 * 320;
            gap_step(&g, EV_TICK, 3900, ZB_TX_DO_WAIT, t);
            CHECK_EQ(g.rng.used, 4);
            gap_step(&g, EV_ACK, 3910, ZB_TX_DO_WAIT, t); /* too late, as during a backoff */
            gap_step(&g, EV_TICK, t - 1, ZB_TX_DO_WAIT, t);
            gap_step(&g, EV_TICK, t, ZB_TX_DO_CCA, 0);
            /* busy after the gap: r = 0, so at once */
            gap_step(&g, EV_BUSY, t, ZB_TX_DO_CCA, 0);
            gap_step(&g, EV_CLEAR, t, ZB_TX_DO_TRANSMIT, 0);
            /* a radio fault is not a missing ACK */
            gap_step(&g, EV_FAULT, t + 100, ZB_TX_DO_WAIT, t + 100 + 320);
            CHECK_EQ(g.rng.used, 6);
            gap_step(&g, EV_TICK, t + 420, ZB_TX_DO_CCA, 0);
            gap_step(&g, EV_CLEAR, t + 420, ZB_TX_DO_TRANSMIT, 0);
            gap_step(&g, EV_SENT, t + 2000, ZB_TX_DO_LISTEN_ACK, t + 2864);
            const zb_mac_tx_action_t c = gap_step(&g, EV_ACK, t + 2544, ZB_TX_DO_COMPLETE, 0);
            CHECK(c.acked && c.attempts == 2);
            /* the interframe space is what it was, and the next frame starts without a gap */
            const zb_mac_tx_action_t n = zb_mac_tx_start(&g.tx, &g.req, g.base + t + 2600);
            CHECK(n.kind == ZB_TX_DO_WAIT && n.at_us == g.base + t + 2544 + ZB_IFS_LONG_US);
            gap_step(&g, EV_TICK, t + 3184, ZB_TX_DO_WAIT, t + 3184 + 320);
            CHECK_EQ(g.rng.used, 7);
        }
}

TEST(retry_gap_with_zero_slots_and_without_csma)
{
    static const uint32_t zero[4] = {0};
    for (size_t b = 0; b < sizeof gap_bases / sizeof gap_bases[0]; b++)
        for (unsigned csma = 0; csma < 2; csma++) {
            gap_t g;
            gap_start(&g, gap_bases[b], 1500, zero, csma);
            zb_mac_tx_start(&g.tx, &g.req, g.base);
            if (csma)
                gap_step(&g, EV_CLEAR, 0, ZB_TX_DO_TRANSMIT, 0);
            gap_step(&g, EV_SENT, 2000, ZB_TX_DO_LISTEN_ACK, 2864);
            gap_step(&g, EV_TICK, 2864, ZB_TX_DO_WAIT, 4364);
            gap_step(&g, EV_TICK, 4363, ZB_TX_DO_WAIT, 4364);
            gap_step(&g, EV_TICK, 4364, csma ? ZB_TX_DO_CCA : ZB_TX_DO_TRANSMIT, 0);
            CHECK_EQ(g.rng.used, 2 * csma);
        }
}

TEST(retry_gap_abort_and_last_attempt)
{
    static const uint32_t rng[] = {0, 4};
    gap_t g;
    gap_start(&g, 0xFFFFF000, 3000, rng, true);
    zb_mac_tx_start(&g.tx, &g.req, g.base);
    gap_step(&g, EV_CLEAR, 0, ZB_TX_DO_TRANSMIT, 0);
    gap_step(&g, EV_SENT, 2000, ZB_TX_DO_LISTEN_ACK, 2864);
    gap_step(&g, EV_TICK, 2864, ZB_TX_DO_WAIT, 2864 + 3000 + 1280);
    zb_mac_tx_action_t a = gap_step(&g, EV_ABORT, 3000, ZB_TX_DO_COMPLETE, 0); /* inside the gap */
    CHECK(a.status == RCP_TX_ABORTED && a.attempts == 1 && !a.acked);
    CHECK_EQ(zb_mac_tx_current(&g.tx).kind, ZB_TX_DO_IDLE);
    /* The next frame starts at once: nothing of the gap is left. No retry left, no gap either. */
    g.req.csma = false;
    g.req.max_retries = 0;
    CHECK_EQ(zb_mac_tx_start(&g.tx, &g.req, g.base + 3001).kind, ZB_TX_DO_TRANSMIT);
    gap_step(&g, EV_SENT, 5000, ZB_TX_DO_LISTEN_ACK, 5864);
    a = gap_step(&g, EV_TICK, 5864, ZB_TX_DO_COMPLETE, 0);
    CHECK_EQ(a.status, RCP_TX_NO_ACK);
}

TEST(worst_case_duration_with_the_longest_gap)
{
    /* As worst_case_duration: the gap adds 7 * ZB_RETRY_GAP_MAX_US and stays below 0.5 s. */
    unsigned rng = 0, cca = 0;
    const rcp_tx_request_t req = {.len = 127, .psdu = {0x61, 0x88, SEQ}, .csma = true,
                                  .max_backoffs = 5, .max_retries = 7};
    zb_mac_tx_t tx;
    zb_mac_tx_init(&tx, THRESHOLD, largest, &rng);
    tx.retry_gap_us = ZB_RETRY_GAP_MAX_US;
    uint32_t now = 0;
    zb_mac_tx_action_t a = zb_mac_tx_start(&tx, &req, now);
    while (a.kind != ZB_TX_DO_COMPLETE) {
        zb_mac_tx_event_t ev = {.kind = ZB_TX_EV_TICK, .ok = true};
        if (a.kind == ZB_TX_DO_WAIT) {
            now = a.at_us;
        } else if (a.kind == ZB_TX_DO_CCA) {
            ev.kind = ZB_TX_EV_CCA;
            ev.energy_dbm = ++cca % 6 ? LOUD : QUIET;
        } else if (a.kind == ZB_TX_DO_TRANSMIT) {
            now += 192 + ZB_PPDU_US(127);
            ev.kind = ZB_TX_EV_TX_DONE;
        } else {
            now = a.at_us + ZB_ACK_EXTEND_US;
        }
        ev.now_us = now;
        a = zb_mac_tx_event(&tx, &ev);
    }
    CHECK(a.status == RCP_TX_NO_ACK && a.attempts == 8);
    CHECK_EQ(rng, 48);
    CHECK_EQ(now, 8 * (146 * 320 + 192 + 4256 + 864 + 400) + 7 * ZB_RETRY_GAP_MAX_US);
    CHECK(now < 500000);
}

ZBTEST_MAIN()
