// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * rcp_radio_ops_t with a simulated radio: what sdr_radio does on the target, on one thread.
 * Follows docs/INTERFACES.md sections 3 and 4. All protocol decisions come from zb_mac.
 *
 * Event functions ("the radio loop") never call spinel; results wait in rings until process().
 * A synchronous op that must wait for the frame on air runs the event list itself (settle).
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sim.h"
#include "zb_energy.h"
#include "zb_mac_rx.h"
#include "zb_mac_tx.h"
#include "zb_spsc.h"
#include "zb_srcmatch.h"

#define RETUNE_US 4000u  /* docs/INTERFACES.md 4.3 */
#define FRONT_END_US 75u /* receive -> transmit, the estimate of 4.1.1 */
#define TICK_US 64u      /* one receive block */
#define ACK_LATE_US 10u
#define ACK_MAX_LATE_US 100u
#define MAX_POWER 8
#define MIN_POWER (-10)
#define RESULTS 16u

unsigned sim_ack_delay_us = ZB_TURNAROUND_US;

static struct {
    const rcp_radio_callbacks_t *cb;
    void *cb_ctx;
    rcp_radio_stats_t stats;

    /* configuration */
    bool enabled;
    uint8_t home;  /* listening channel */
    uint8_t epoch; /* number of set_channel calls */
    int8_t power;
    zb_mac_rx_cfg_t cfg;
    zb_srcmatch_t match;

    /* front end */
    uint8_t tuned;
    bool retuning;
    bool dac_busy;
    int listening;         /* what the PHY was last told */
    uint64_t rx_since;     /* receiver running without interruption */
    unsigned retune_epoch; /* a newer retune replaces the older */

    /* receiver */
    bool rx_active;
    uint64_t rx_sfd;
    zb_mac_rx_t rx;
    uint8_t rx_psdu[ZB_PSDU_MAX];
    bool ack_owed;
    bool ack_fp;
    bool ack_deliver; /* ack_frame goes to the host once the ACK has started */
    rcp_rx_frame_t ack_frame;
    zb_spsc_t rx_ring;
    rcp_rx_frame_t rx_slot[RCP_RX_QUEUE_LEN];

    /* transmitter */
    zb_txq_t txq;
    zb_mac_tx_t tx;
    bool tx_active;
    bool hold; /* start nothing new: a synchronous op is waiting */
    unsigned tx_epoch;
    rcp_tx_result_t report;
    zb_spsc_t result_ring;
    rcp_tx_result_t result_slot[RESULTS];

    /* energy scan */
    bool scan_wanted, scanning, scan_ready;
    unsigned scan_epoch;
    uint8_t scan_channel;
    uint16_t scan_ms;
    uint64_t scan_end;
    double scan_max;
} s;

static void pump(void);
static void tx_do(zb_mac_tx_action_t act);

static uint32_t rng(void *ctx)
{
    (void)ctx;
    return sim_rand();
}

static uint64_t time_of(uint32_t sample)
{
    const uint64_t here = sim_now * 16u;
    return (here + (uint64_t)(int64_t)(int32_t)(sample - (uint32_t)here)) / 16u;
}

static int8_t to_dbm(double v)
{
    const long r = lround(v);
    return (int8_t)(r < -127 ? -127 : r > 127 ? 127 : r);
}

/* ---- front end --------------------------------------------------------------------------- */

static void update_receiver(void)
{
    const bool on = s.enabled && !s.retuning && !s.dac_busy && !s.scanning &&
                    (s.cfg.rx_on || s.tx_active);
    const int want = on ? s.tuned : -1;
    if (want == s.listening)
        return;
    s.listening = want;
    s.rx_active = false;
    s.rx_since = sim_now;
    phy->listen(want);
}

static void retuned(void *ctx, uint64_t epoch)
{
    (void)ctx;
    if (epoch != s.retune_epoch)
        return;
    s.retuning = false;
    update_receiver();
    pump();
}

/* True if the synthesizer is on the channel; otherwise it is under way and pump follows. */
static bool tune(uint8_t channel)
{
    if (s.tuned == channel)
        return !s.retuning;
    s.tuned = channel;
    s.retuning = true;
    update_receiver();
    sim_at(sim_now + RETUNE_US, retuned, NULL, ++s.retune_epoch);
    return false;
}

static void dac_done(void *ctx, uint64_t arg)
{
    (void)ctx;
    (void)arg;
    s.dac_busy = false;
    update_receiver();
    pump();
}

/* ---- receive ------------------------------------------------------------------------------ */

static void queue_rx(const rcp_rx_frame_t *f)
{
    uint32_t i;
    if (!zb_spsc_can_push(&s.rx_ring, &i))
        abort(); /* the slot was checked before, and only this side fills it */
    s.rx_slot[i] = *f;
    zb_spsc_push(&s.rx_ring);
}

static void ack_start(void *ctx, uint64_t due)
{
    (void)ctx;
    if (!s.ack_owed)
        return; /* reset meanwhile */
    s.ack_owed = false;
    const int64_t late = (int64_t)(sim_now - due);
    if (late > (int64_t)ACK_MAX_LATE_US || s.scanning || s.dac_busy || !s.enabled || s.retuning ||
        s.tuned != s.ack_frame.channel) {
        s.stats.ack_suppressed++;
        sim_log("rcp   ACK suppressed, %lld us late", (long long)late);
    } else {
        uint8_t ack[ZB_ACK_LEN];
        zb_mac_build_ack(ack, s.ack_frame.psdu[2], s.ack_fp);
        s.dac_busy = true;
        update_receiver();
        s.stats.ack_sent++;
        s.stats.ack_late += late > (int64_t)ACK_LATE_US;
        if (-late < s.stats.ack_slack_min_us)
            s.stats.ack_slack_min_us = (int32_t)-late;
        const int peer = air_last_peer(due - ZB_TURNAROUND_US);
        const uint64_t end = air_send(SRC_RCP, s.tuned, s.power, ack, sizeof ack, 0);
        script_saw_ack(SRC_RCP, peer, s.ack_fp);
        sim_at(end, dac_done, NULL, 0);
        if (s.ack_fp)
            s.ack_frame.flags |= RCP_RX_FLAG_ACKED_FP;
    }
    if (s.ack_deliver)
        queue_rx(&s.ack_frame);
    pump();
}

static void rx_end(const zb_demod_event_t *ev, uint64_t end)
{
    const zb_mac_verdict_t v = *zb_mac_rx_end(&s.rx, ev->fcs_ok);
    s.rx_active = false;
    if (!ev->fcs_ok) {
        s.stats.rx_bad_fcs++;
        sim_log("rcp   bad FCS");
        return;
    }
    s.stats.rx_good++;
    rcp_rx_frame_t f = {.timestamp_us = s.rx_sfd, .lqi = ev->lqi, .channel = s.tuned,
                        .len = ev->len};
    memcpy(f.psdu, s.rx_psdu, ev->len);
    f.rssi_dbm = to_dbm(phy->energy(s.tuned, s.rx_sfd, end));

    const bool deliver = v.accept == ZB_DECISION_YES, ack = v.ack == ZB_DECISION_YES;
    uint32_t slot;
    if (!deliver && !v.is_ack)
        s.stats.rx_filtered++;
    if ((deliver || ack) && !zb_spsc_can_push(&s.rx_ring, &slot)) {
        s.stats.rx_dropped++; /* no ACK either: the sender will repeat it */
        sim_log("rcp   receive ring full");
    } else if (ack) {
        s.ack_owed = true;
        s.ack_fp = v.fp;
        s.ack_frame = f;
        s.ack_deliver = deliver;
        sim_at(end + sim_ack_delay_us, ack_start, NULL, end + ZB_TURNAROUND_US);
    } else if (deliver) {
        queue_rx(&f);
    }
    if (v.is_ack && s.tx_active) {
        s.report.ack_rssi_dbm = f.rssi_dbm;
        s.report.ack_lqi = f.lqi;
        s.report.timestamp_us = f.timestamp_us;
        const zb_mac_tx_event_t e = {.kind = ZB_TX_EV_ACK, .now_us = (uint32_t)end,
                                     .ack_seq = s.rx.hdr.seq, .ack_fp = s.rx.hdr.frame_pending};
        tx_do(zb_mac_tx_event(&s.tx, &e));
    }
}

void radio_rx_event(const zb_demod_event_t *ev)
{
    const uint64_t t = time_of(ev->sample);
    switch (ev->kind) {
    case ZB_DEMOD_EV_SFD: s.rx_sfd = t; break;
    case ZB_DEMOD_EV_PHR:
        zb_mac_rx_begin(&s.rx, &s.cfg, ev->len);
        s.rx_active = true;
        break;
    case ZB_DEMOD_EV_BYTE:
        s.rx_psdu[ev->index] = ev->value;
        (void)zb_mac_rx_byte(&s.rx, ev->value);
        break;
    case ZB_DEMOD_EV_END: rx_end(ev, t); break;
    case ZB_DEMOD_EV_ABORT: s.rx_active = false; break;
    default: break;
    }
}

/* ---- transmit ----------------------------------------------------------------------------- */

static void push_result(const rcp_tx_result_t *res)
{
    uint32_t i;
    if (!zb_spsc_can_push(&s.result_ring, &i))
        abort(); /* pump starts nothing while it is full, and spinel allows 14 */
    s.result_slot[i] = *res;
    zb_spsc_push(&s.result_ring);
}

static void tx_feed(zb_mac_tx_ev_kind_t kind, bool carrier, int8_t dbm)
{
    const zb_mac_tx_event_t e = {.kind = kind, .now_us = (uint32_t)sim_now, .carrier = carrier,
                                 .energy_dbm = dbm, .ok = true};
    if (kind == ZB_TX_EV_CCA) {
        s.stats.cca_busy += carrier || (s.tx.cca_threshold_dbm != -128 &&
                                        dbm > s.tx.cca_threshold_dbm);
    }
    tx_do(zb_mac_tx_event(&s.tx, &e));
}

static void tx_tick(void *ctx, uint64_t epoch)
{
    (void)ctx;
    if (epoch == s.tx_epoch)
        tx_feed(ZB_TX_EV_TICK, phy->in_frame(), 0);
}

static void tx_cca(void *ctx, uint64_t epoch)
{
    (void)ctx;
    if (epoch != s.tx_epoch)
        return;
    if (phy->in_frame())
        tx_feed(ZB_TX_EV_CCA, true, 0);
    else if (s.ack_owed || s.dac_busy || sim_now - s.rx_since < ZB_CCA_US)
        sim_at(sim_now + ZB_SYMBOL_US, tx_cca, NULL, epoch);
    else
        tx_feed(ZB_TX_EV_CCA, false, to_dbm(phy->energy(s.tuned, sim_now - ZB_CCA_US, sim_now)));
}

static void tx_on_air_done(void *ctx, uint64_t epoch)
{
    (void)ctx;
    s.dac_busy = false;
    update_receiver();
    if (epoch == s.tx_epoch)
        tx_feed(ZB_TX_EV_TX_DONE, false, 0);
}

static void tx_on_air(void *ctx, uint64_t epoch)
{
    (void)ctx;
    if (epoch != s.tx_epoch)
        return;
    if (s.ack_owed || s.dac_busy) { /* our ACK first */
        sim_at(sim_now + FRONT_END_US, tx_on_air, NULL, epoch);
        return;
    }
    const rcp_tx_request_t *q = zb_txq_peek(&s.txq);
    s.dac_busy = true;
    update_receiver();
    s.stats.tx_attempts++;
    s.report.timestamp_us = sim_now + ZB_SHR_US;
    const int8_t dbm = q->tx_power_dbm == RCP_TX_POWER_DEFAULT ? s.power : q->tx_power_dbm;
    sim_at(air_send(SRC_RCP, q->channel, dbm, q->psdu, q->len, 0), tx_on_air_done, NULL, epoch);
}

static void tx_complete(const zb_mac_tx_action_t *act)
{
    const rcp_tx_request_t *q = zb_txq_peek(&s.txq);
    s.report.tid = q->tid;
    s.report.status = act->status;
    s.report.attempts = act->attempts;
    s.report.acked = act->acked;
    s.report.ack_seq = q->psdu[2];
    s.report.ack_fp = act->ack_fp;
    s.report.channel = q->channel;
    s.stats.tx_ok += act->status == RCP_TX_OK;
    s.stats.tx_no_ack += act->status == RCP_TX_NO_ACK;
    s.stats.tx_cca_failure += act->status == RCP_TX_CCA_FAILURE;
    static const char *const names[] = {"ok", "no ack", "cca failure", "aborted", "failed"};
    sim_log("rcp   transmit tid %u: %s, %u on air", q->tid, names[act->status], act->attempts);
    push_result(&s.report);
    if (q->channel_epoch == s.epoch)
        s.home = q->rx_channel_after;
    zb_txq_pop(&s.txq);
    s.tx_active = false;
    s.report = (rcp_tx_result_t){0};
    (void)tune(s.home);
    update_receiver();
    pump();
}

/* Carry out one action of the state machine. Whatever was planned for the last one is void. */
static void tx_do(zb_mac_tx_action_t act)
{
    const uint64_t epoch = ++s.tx_epoch;
    const rcp_tx_request_t *q = zb_txq_peek(&s.txq);
    switch (act.kind) {
    case ZB_TX_DO_IDLE: break;
    case ZB_TX_DO_WAIT: {
        const int32_t d = (int32_t)(act.at_us - (uint32_t)sim_now);
        sim_at(sim_now + (uint64_t)(d > 0 ? d : 0), tx_tick, NULL, epoch);
        break;
    }
    case ZB_TX_DO_CCA: tx_cca(NULL, epoch); break;
    case ZB_TX_DO_TRANSMIT: {
        int32_t d = FRONT_END_US;
        if (q->timed && act.attempts == 0) {
            const int32_t due = (int32_t)(q->sfd_at_us - ZB_SHR_US - (uint32_t)sim_now);
            d = due > d ? due : d;
        }
        sim_at(sim_now + (uint64_t)d, tx_on_air, NULL, epoch);
        break;
    }
    case ZB_TX_DO_LISTEN_ACK: sim_at(sim_now + TICK_US, tx_tick, NULL, epoch); break;
    case ZB_TX_DO_COMPLETE: tx_complete(&act); break;
    default: break;
    }
}

/* ---- energy scan -------------------------------------------------------------------------- */

static void scan_step(void *ctx, uint64_t epoch)
{
    (void)ctx;
    if (epoch != s.scan_epoch || !s.scanning)
        return;
    if (sim_now > s.scan_end - (uint64_t)s.scan_ms * 1000u) {
        const double e = phy->energy(s.scan_channel, sim_now - ZB_CCA_US, sim_now);
        if (e > s.scan_max)
            s.scan_max = e;
    }
    if (sim_now >= s.scan_end) {
        s.scanning = false;
        s.scan_ready = true;
        sim_log("rcp   energy ch%u %d dBm", s.scan_channel, to_dbm(s.scan_max));
        s.tuned = s.scan_channel;
        if (tune(s.home))
            update_receiver();
        pump();
        return;
    }
    sim_at(sim_now + ZB_CCA_US < s.scan_end ? sim_now + ZB_CCA_US : s.scan_end, scan_step, NULL,
           epoch);
}

/* ---- scheduler ----------------------------------------------------------------------------- */

/* Start whatever may start now. Called whenever something has ended or was added. */
static void pump(void)
{
    if (!s.enabled || s.tx_active || s.scanning || s.hold || s.ack_owed || s.dac_busy ||
        s.retuning)
        return;
    if (s.scan_wanted) {
        s.scan_wanted = false;
        s.scanning = true;
        s.scan_max = -128.0;
        s.scan_end = sim_now + RETUNE_US + s.scan_ms * 1000u;
        update_receiver();
        sim_at(sim_now + RETUNE_US, scan_step, NULL, ++s.scan_epoch);
        return;
    }
    const rcp_tx_request_t *q = zb_txq_peek(&s.txq);
    uint32_t i;
    if (!q || !zb_spsc_can_push(&s.result_ring, &i))
        return;
    if (!tune(q->channel))
        return; /* pump comes again */
    s.tx_active = true;
    update_receiver();
    s.report = (rcp_tx_result_t){0};
    tx_do(zb_mac_tx_start(&s.tx, q, (uint32_t)sim_now));
}

/* Let the transmission in progress (all attempts), its ACKs and a frame being received finish. */
static void settle(void)
{
    s.hold = true;
    while (s.tx_active || s.rx_active || s.ack_owed || s.dac_busy || s.retuning)
        if (!sim_step())
            abort();
    s.hold = false;
}

/* Give up all transmit work as soon as nothing is on air. */
static void abort_tx(void)
{
    s.hold = true;
    while (s.ack_owed || s.dac_busy)
        if (!sim_step())
            abort();
    if (s.tx_active) {
        const zb_mac_tx_event_t e = {.kind = ZB_TX_EV_ABORT, .now_us = (uint32_t)sim_now};
        tx_do(zb_mac_tx_event(&s.tx, &e));
    }
    const rcp_tx_request_t *q;
    while ((q = zb_txq_peek(&s.txq))) {
        const rcp_tx_result_t res = {.tid = q->tid, .status = RCP_TX_ABORTED,
                                     .channel = q->channel};
        push_result(&res);
        zb_txq_pop(&s.txq);
    }
    s.scan_wanted = s.scanning = s.scan_ready = false;
    s.scan_epoch++;
    s.rx_active = false;
    while (s.retuning)
        if (!sim_step())
            abort();
    s.hold = false;
}

/* ---- ops ------------------------------------------------------------------------------------ */

static void op_attach(void *p, const rcp_radio_callbacks_t *cb, void *ctx)
{
    (void)p;
    s.cb = cb;
    s.cb_ctx = ctx;
}

static uint64_t factory_eui64(void) { return 0x024553503353494Du; } /* locally administered */

static rcp_err_t op_reset(void *p)
{
    (void)p;
    abort_tx();
    uint32_t i;
    while (zb_spsc_can_pop(&s.result_ring, &i))
        zb_spsc_pop(&s.result_ring);
    while (zb_spsc_can_pop(&s.rx_ring, &i))
        zb_spsc_pop(&s.rx_ring);
    s.enabled = false;
    s.home = s.tuned = ZB_CHANNEL_MIN;
    s.epoch++;
    s.power = 5;
    s.tx.cca_threshold_dbm = -75;
    zb_srcmatch_clear(&s.match);
    s.cfg = (zb_mac_rx_cfg_t){.pan_id = 0xFFFF, .short_addr = 0xFFFE, .ext_addr = factory_eui64(),
                              .srcmatch = &s.match};
    update_receiver();
    return RCP_OK;
}

static void op_get_info(void *p, rcp_radio_info_t *out)
{
    (void)p;
    *out = (rcp_radio_info_t){.hwaddr = factory_eui64(), .rx_sensitivity_dbm = -92,
                              .tx_power_min_dbm = MIN_POWER, .tx_power_max_dbm = MAX_POWER,
                              .tx_power_default_dbm = 5, .cca_threshold_default_dbm = -75};
}

static void op_get_stats(void *p, rcp_radio_stats_t *out)
{
    (void)p;
    *out = s.stats;
}

static rcp_err_t op_set_enabled(void *p, bool on)
{
    (void)p;
    if (on == s.enabled)
        return RCP_OK; /* in particular, do not retune under an off-channel transmission */
    if (!on)
        abort_tx(); /* finished frames keep their reports; received ones are of no use any more */
    s.enabled = on;
    update_receiver();
    if (on && !tune(s.home))
        return RCP_OK;
    pump();
    return RCP_OK;
}

/* Changes that must not hit a frame being received, or the attempts of one being sent. */
#define SETTLED(change)                                                                            \
    do {                                                                                           \
        (void)p;                                                                                   \
        settle();                                                                                  \
        change;                                                                                    \
        update_receiver();                                                                         \
        pump();                                                                                    \
        return RCP_OK;                                                                             \
    } while (0)

static rcp_err_t op_set_rx_on(void *p, bool on) { SETTLED(s.cfg.rx_on = on); }
static rcp_err_t op_set_pan_id(void *p, uint16_t v) { SETTLED(s.cfg.pan_id = v); }
static rcp_err_t op_set_short(void *p, uint16_t v) { SETTLED(s.cfg.short_addr = v); }
static rcp_err_t op_set_ext(void *p, uint64_t v) { SETTLED(s.cfg.ext_addr = v); }
static rcp_err_t op_set_promisc(void *p, rcp_promisc_t m) { SETTLED(s.cfg.promisc = m); }

static rcp_err_t op_set_channel(void *p, uint8_t channel)
{
    (void)p;
    if (channel < ZB_CHANNEL_MIN || channel > ZB_CHANNEL_MAX)
        return RCP_ERR_INVALID_ARG;
    if (s.scanning || s.scan_wanted)
        return RCP_ERR_INVALID_STATE;
    s.epoch++;
    settle();
    s.home = channel;
    (void)tune(channel);
    settle(); /* synchronous: listening there when it returns */
    pump();
    return RCP_OK;
}

static rcp_err_t op_set_tx_power(void *p, int8_t dbm, int8_t *actual)
{
    (void)p;
    s.power = (int8_t)(dbm > MAX_POWER ? MAX_POWER : dbm < MIN_POWER ? MIN_POWER : dbm);
    *actual = s.power;
    return RCP_OK;
}

static rcp_err_t op_set_cca(void *p, int8_t dbm)
{
    (void)p;
    s.tx.cca_threshold_dbm = dbm;
    return RCP_OK;
}

static rcp_err_t op_match_enable(void *p, bool on)
{
    (void)p;
    zb_srcmatch_enable(&s.match, on);
    return RCP_OK;
}

static rcp_err_t op_match_short(void *p, rcp_src_match_op_t op, const uint16_t *list, size_t n)
{
    (void)p;
    return zb_srcmatch_update_short(&s.match, op, list, n);
}

static rcp_err_t op_match_ext(void *p, rcp_src_match_op_t op, const uint64_t *list, size_t n)
{
    (void)p;
    return zb_srcmatch_update_ext(&s.match, op, list, n);
}

static rcp_err_t op_submit_tx(void *p, const rcp_tx_request_t *req)
{
    (void)p;
    if (!s.enabled)
        return RCP_ERR_INVALID_STATE;
    rcp_tx_request_t q = *req;
    q.channel_epoch = s.epoch;
    const rcp_err_t e = zb_txq_push(&s.txq, &q);
    if (e == RCP_OK)
        pump();
    return e;
}

static rcp_err_t op_energy_scan(void *p, uint8_t channel, uint16_t ms)
{
    (void)p;
    if (!s.enabled || s.scan_wanted || s.scanning || s.scan_ready)
        return RCP_ERR_INVALID_STATE;
    if (channel < ZB_CHANNEL_MIN || channel > ZB_CHANNEL_MAX || ms == 0)
        return RCP_ERR_INVALID_ARG;
    s.scan_channel = channel;
    s.scan_ms = ms;
    s.scan_wanted = true;
    pump();
    return RCP_OK;
}

static rcp_err_t op_get_rssi(void *p, int8_t *dbm)
{
    (void)p;
    *dbm = ZB_DBM_INVALID;
    if (s.listening < 0)
        return RCP_ERR_INVALID_STATE;
    const uint64_t from = sim_now > ZB_CCA_US ? sim_now - ZB_CCA_US : 0;
    *dbm = to_dbm(phy->energy(s.tuned, from, sim_now));
    return RCP_OK;
}

static void op_process(void *p)
{
    (void)p;
    uint32_t i;
    for (unsigned k = 0; k < RCP_RX_QUEUE_LEN && zb_spsc_can_pop(&s.rx_ring, &i); k++) {
        const rcp_rx_frame_t f = s.rx_slot[i];
        zb_spsc_pop(&s.rx_ring);
        s.cb->rx_frame(s.cb_ctx, &f);
    }
    for (unsigned k = 0; k < RCP_TX_QUEUE_LEN && zb_spsc_can_pop(&s.result_ring, &i); k++) {
        const rcp_tx_result_t res = s.result_slot[i];
        zb_spsc_pop(&s.result_ring);
        s.cb->tx_done(s.cb_ctx, &res);
    }
    if (s.scan_ready && !s.retuning) {
        s.scan_ready = false;
        s.cb->energy_scan_done(s.cb_ctx, s.scan_channel, to_dbm(s.scan_max));
    }
    pump(); /* the result ring may have been full */
}

static void op_platform_reset(void *p)
{
    sim_log("rcp   platform reset");
    (void)op_reset(p);
}

static const rcp_radio_ops_t ops = {
    .attach = op_attach,
    .reset = op_reset,
    .get_info = op_get_info,
    .get_stats = op_get_stats,
    .set_enabled = op_set_enabled,
    .set_rx_on = op_set_rx_on,
    .set_channel = op_set_channel,
    .set_pan_id = op_set_pan_id,
    .set_short_addr = op_set_short,
    .set_ext_addr = op_set_ext,
    .set_promiscuous = op_set_promisc,
    .set_tx_power = op_set_tx_power,
    .set_cca_threshold = op_set_cca,
    .src_match_enable = op_match_enable,
    .src_match_short = op_match_short,
    .src_match_ext = op_match_ext,
    .submit_tx = op_submit_tx,
    .energy_scan = op_energy_scan,
    .get_rssi = op_get_rssi,
    .process = op_process,
    .platform_reset = op_platform_reset,
};

void radio_init(rcp_radio_t *out)
{
    memset(&s, 0, sizeof s);
    s.listening = -1;
    s.tuned = s.home = ZB_CHANNEL_MIN;
    s.stats.ack_slack_min_us = INT32_MAX;
    zb_srcmatch_init(&s.match);
    zb_txq_init(&s.txq);
    zb_mac_tx_init(&s.tx, -75, rng, NULL);
    zb_spsc_init(&s.rx_ring, RCP_RX_QUEUE_LEN);
    zb_spsc_init(&s.result_ring, RESULTS);
    *out = (rcp_radio_t){.ops = &ops, .ctx = &s};
}

void radio_log_stats(void)
{
    const rcp_radio_stats_t *t = &s.stats;
    sim_log("stats rx good %u, bad fcs %u, filtered %u, dropped %u; ack sent %u, late %u, "
            "suppressed %u; tx attempts %u, ok %u, no ack %u, cca failure %u, cca busy %u",
            t->rx_good, t->rx_bad_fcs, t->rx_filtered, t->rx_dropped, t->ack_sent, t->ack_late,
            t->ack_suppressed, t->tx_attempts, t->tx_ok, t->tx_no_ack, t->tx_cca_failure,
            t->cca_busy);
}
