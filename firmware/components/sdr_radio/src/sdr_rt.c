/*
 * sdr_rt.c - the radio loop on core 1.
 * SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
 *
 * Register sequences, bank rotation, sentinels, DAC fire and bank refill are taken from
 * firmware/bringup/main/zrx.h, which adapts daniloc/esp32s3-zigbee-sdr @ c87432a (live.h, uplink.h),
 * MIT, Copyright (c) 2026 Danilo Campos; notice in firmware/components/README.md.
 *
 * Everything here is in IRAM/DRAM (linker.lf). The driver functions it calls to turn the front end
 * around are partly in flash: only a paused radio allows flash writes (sdr_radio_pause).
 *
 * One thread of control: receive a block, let the demodulator call on_event, act on a finished
 * frame, let the transmit state machine take one step, look for a command, repeat.
 */
#include <errno.h>
#include <string.h>

#include "esp_cpu.h"
#include "sdkconfig.h"
#ifdef CONFIG_SDR_RADIO_ACK_SELFTEST
#include "esp_heap_caps.h"
#endif
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "soc/sensitive_reg.h"
#include "soc/soc.h"
#include "xtensa/config/core.h"
#include "xtensa/xtruntime.h"

#include "esp_sdr/esp_sdr.h"
#include "esp_sdr/esp_sdr_tx.h"

#include "sdr_os.h"

#include "sdr_exp.h"
#include "sdr_priv.h"
#include "zb_demod.h"

/* Internals of esp_sdr that its own fast paths use; not in its public headers. */
extern bool esp_sdr_turn_retune;
extern uint32_t esp_sdr_turn_settle_us;
extern sdr_mutex_t esp_sdr_lock;
int esp_sdr_dac_begin(enum esp_sdr_rate rate);
void esp_sdr_dac_end(void);
bool esp_sdr_rx_gain_refresh_after(uint32_t ms);

_Static_assert(SDR_DAC_SEAM == ESP_SDR_SEAM_CYCLES / 6u, "DAC seam");
_Static_assert(CONFIG_SDR_RADIO_RETRY_GAP_US <= ZB_RETRY_GAP_MAX_US, "retry gap");

#define CTRL 0x60033d5cu   /* dump engine: BIT31 run, 17+14 circular, 16 = 16 MS/s */
#define INDEX (CTRL + 4u)  /* write position, words */
#define DAC (CTRL + 8u)    /* BIT31 run, 19 trigger, 18 done, 13:0 count */
#define CONFIG 0x60033d90u /* lane selectors */
#define CONFIG_IQ 0xc2040u
#define USAGE SENSITIVE_INTERNAL_SRAM_USAGE_3_REG
#define USAGE_M ((uint32_t)SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE_M)
#define USAGE_S SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE_S
#define CAPTURE_RUN (BIT(31) | BIT(17) | BIT(16) | BIT(14))

#define RING 16384u
#define BLOCK ZB_RX_BLOCK
#define CYC_US 240u
#define CYC_SAMPLE 15u
#define FRAME_BLOCK 256u       /* block length from the PHR on: the end of the frame is seen sooner */
#define MARKS 48u              /* sentinels after the planned end of a block */
#define SENTINEL 0xa5a0055au   /* samples never set bits 31:28 */
#define OVERRUN_SAMPLES 13000u /* further behind than this: the ring is about to lap us */
#define ACK_MAX_LATE_US 100
#define ACK_LATE_US 10
#define HIST 4u
#define ENERGY_STRIDE 15u /* odd: 16 would fold a tone n MHz off the centre onto DC, which is removed */
#define STAGE_AHEAD_US 1500
#define TUNE_TRIES 3u
#define TUNE_SLOW_US 5000u /* normal: 3770 to 3960; with "pll_cal exceeds 2ms": 6318 */
#define IDLE_ENERGY 16u  /* with nothing to send, measure the energy of every 16th block only */

/* dBm = 10 log10(LSB^2) + offset - 0.9 dB * (gain index - 64). The slope is from the noise sweep in
 * M1-bringup.md; the offset is an estimate. */
/* UNVERIFIED-HW: absolute RSSI, and with it the CCA threshold and energy scan values. */
#define CAL_SLOPE_Q8 230
const zb_energy_cal_t sdr_cal = {.offset_q8 = CONFIG_SDR_RADIO_RSSI_OFFSET_DB * 256 + 64 * CAL_SLOPE_Q8,
                                 .slope_q8 = CAL_SLOPE_Q8, .table = NULL, .table_len = 0};

/* Target power in quarter dBm, weakest first. Values from jonathanmuller/NoModem
 * components/esp_sdr/src/esp_sdr_tx.c @ 894ad5ba (GPL-3.0-or-later), originally Espressif phy_tx_gain.o. */
/* UNVERIFIED-HW: that these numbers are quarter dBm, and what leaves the antenna. */
static const int16_t ladder_q2[18] = {-148, -124, -110, -99, -78, -63, -53, -30, -16,
                                      -7,   0,    6,    12,  16,  24,  32,  40,  48};

typedef enum { JOB_NONE, JOB_ACK, JOB_DATA } job_kind_t;

static struct {
    zb_demod_t demod;

    /* configuration, changed by commands between frames */
    bool enabled;
    uint8_t home;
    uint8_t tuned; /* 0 = unknown */
    zb_mac_rx_cfg_t cfg;

    /* capture */
    bool capturing;
    bool masked;
    uint32_t irq;
    uint32_t usage_saved, usage_base;
    unsigned active;      /* bank being written */
    uint32_t from;        /* first sample not processed; its low 14 bits are the ring index */
    uint32_t target;      /* planned end of the current block */
    uint32_t mark_at[3];  /* sample number at which bank n has sentinels */
    bool marked[3];
    uint32_t s0, c0;      /* sample s0 was written at CPU cycle c0 ... */
    uint64_t us0;         /* ... and radio time us0 */
    uint32_t started;     /* cycles */
    struct {
        unsigned bank;
        uint32_t first, count;
    } prev;               /* the block before this one, still in its bank */
    unsigned unmeasured;  /* blocks since the last energy measurement */
    uint32_t regain_us;   /* last time the gain was forced because samples showed another */
    unsigned gain_bad;

    /* energy of the newest blocks, [0] newest */
    zb_energy_t hist[HIST];
    unsigned nhist;

    /* frame being received */
    bool ended; /* END seen, not handled yet */
    uint32_t sfd_sample, end_sample;
    bool fcs_ok;
    uint8_t lqi, len;
    zb_mac_rx_t rx;
    uint8_t psdu[ZB_PSDU_MAX];

    /* waveform job that bank 0 should satisfy */
    job_kind_t job;
    uint32_t job_id;
    uint8_t job_seq;
    bool job_fp;
    bool bank_dirty;

    /* transmission in progress */
    bool tx_active;
    zb_mac_tx_action_t act;
    zb_mod_t tx_mod;
    rcp_tx_result_t report;
    uint32_t rnd;
} g;

static zb_mod_lut_t lut; /* 40 KiB */

/* ---- small helpers ------------------------------------------------------------------------ */

static inline uint32_t cycles(void) { return esp_cpu_get_cycle_count(); }
static inline uint32_t now_us(void) { return (uint32_t)esp_timer_get_time(); }
static inline uint32_t cycle_of(uint32_t s) { return g.c0 + (s - g.s0) * CYC_SAMPLE; }
static inline uint64_t us_of(uint32_t s) { return g.us0 + (uint64_t)(int64_t)((int32_t)(s - g.s0) / 16); }
static inline void beat(void) { atomic_fetch_add_explicit(&sdr.heartbeat, 1u, memory_order_relaxed); }

static void irq_off(void)
{
    if (!g.masked) {
        g.irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
        g.masked = true;
    }
}

static void irq_on(void)
{
    if (g.masked) {
        g.masked = false;
        XTOS_RESTORE_INTLEVEL(g.irq);
    }
}

/* Called with the interrupts of core 1 masked: the FromISR variant only takes the kernel spinlock and pokes
 * core 0. */
static void wake(TaskHandle_t task)
{
    if (task)
        vTaskNotifyGiveFromISR(task, NULL);
}

static uint32_t rng(void *ctx)
{
    (void)ctx;
    uint32_t x = g.rnd;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return g.rnd = x;
}

int sdr_tx_step_dbm(int step)
{
    return ladder_q2[step] >> 2; /* cppcheck-suppress shiftNegativeLHS ; right shift, rounds down */
}

int sdr_tx_step(int dbm)
{
    int step = CONFIG_SDR_RADIO_TX_STEP_MAX;
    while (step > 0 && sdr_tx_step_dbm(step) > dbm)
        step--;
    return step;
}

#ifdef CONFIG_SDR_RADIO_LINK_EXP
/* ---- link experiment: state and records ------------------------------------------------------
 *
 * Between the end of a frame and the arming of the DAC only frame_end() and send_ack() store a few words
 * in xp. The record is made after rx_start(), so that the receiver is not off for longer than usual. */

#if CONFIG_SDR_RADIO_LINK_EXP_MODE == 2 /* above SDR_RADIO_TX_STEP_MAX on purpose: see Kconfig */
#define STEP(s) (s)
#define STEP_8 10
#define STEP_9 12
#else
#define STEP(s) ((s) < CONFIG_SDR_RADIO_TX_STEP_MAX ? (s) : CONFIG_SDR_RADIO_TX_STEP_MAX)
#if CONFIG_SDR_RADIO_LINK_EXP_MODE == 1 /* modes 0 and 3 have base arms only */
#define STEP_8 5
#define STEP_9 3
#endif
#endif
#define BASE {0, STEP(7), 0}

const xp_arm_t sdr_exp_arms[XP_ARMS] = {
#if CONFIG_SDR_RADIO_LINK_EXP_MODE == 0
    BASE, BASE, BASE, BASE, BASE, BASE, BASE, BASE, BASE, BASE, BASE, BASE,
#elif CONFIG_SDR_RADIO_LINK_EXP_MODE == 3
    BASE, BASE, /* the ACKs are not varied, see sdr_exp_gaps */
#else
    BASE, BASE, BASE, /* control */
    {-30, STEP(7), 0}, {-10, STEP(7), 0}, {10, STEP(7), 0}, {30, STEP(7), 0}, {100, STEP(7), 0},
    {0, STEP(STEP_8), 0}, {0, STEP(STEP_9), 0},
    {0, STEP(7), XP_SHORT_LEAD}, {0, STEP(7), XP_LONG_TAIL},
#endif
};

const uint16_t sdr_exp_gaps[XP_GAPS] = {
#if CONFIG_SDR_RADIO_LINK_EXP_MODE == 3
    0, 1500, 3000,
#else
    CONFIG_SDR_RADIO_RETRY_GAP_US,
#endif
};

static struct {
    uint32_t rnd; /* not g.rnd, which drives CSMA */
    uint16_t n;   /* records made, also those that found the ring full */
    uint8_t arm;  /* for the next ACK */

    /* written before and by send_ack() */
    uint32_t t_us;
    int32_t delay, slack, late; /* cycles */
    uint32_t done;
    int8_t rssi;
    bool sent;

    /* the ACK record waits for the energy of the first block after it */
    bool pending;
    uint32_t window; /* sdr.diag.windows when it was made */
    xp_rec_t a;

    /* our frame */
    uint8_t tx_arm, attempt;
    uint32_t bank_t, bank_n, seam;
    uint32_t tx_end; /* cycles */

    /* waiting for its ACK */
    bool listening, other_ack, other_frame;
    uint32_t tx_us, sfd, bad_fcs, aborted;
    zb_energy_t best;
    uint32_t most;
    int16_t best_us;
} xp;

/* 0 to n - 1 */
static uint8_t xp_draw(uint32_t n)
{
    uint32_t x = xp.rnd;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    xp.rnd = x;
    return (uint8_t)(((uint64_t)x * n) >> 32);
}

static inline int16_t xp_us(int32_t c) /* cycles to us, saturated */
{
    c /= (int32_t)CYC_US;
    return (int16_t)(c > INT16_MAX ? INT16_MAX : c < INT16_MIN ? INT16_MIN : c);
}

static void xp_push(xp_rec_t *r)
{
    uint32_t i;
    r->n = xp.n++;
    if (!zb_spsc_can_push(&sdr_exp.ring, &i))
        return;
    sdr_exp.slot[i] = *r;
    zb_spsc_push(&sdr_exp.ring);
}

/* What is known about the frame that ended last. Everything used here stays as it is until the
 * demodulator gets new samples. */
static void xp_describe(xp_rec_t *r, uint8_t kind, uint32_t t_us, int8_t rssi)
{
    const zb_mac_hdr_t *h = &g.rx.hdr;
    *r = (xp_rec_t){.t_us = t_us, .kind = kind, .arm = xp.arm, .seq = g.psdu[2], .len = g.len,
                    .rssi = rssi, .energy = XP_NONE, .lqi = g.lqi, .addr = 0xFFFFu};
    if ((h->have & ZB_HAVE_SRC) && h->src_mode != ZB_MAC_ADDR_NONE)
        r->addr = h->src_mode == ZB_MAC_ADDR_SHORT ? h->src_short : (uint16_t)h->src_ext;
    r->fcs = (uint16_t)(g.psdu[g.len - 2u] | g.psdu[g.len - 1u] << 8);
    r->cfo_khz = (int16_t)((zb_demod_carrier(&g.demod) >> 16) * 2000 / 65536);
}

/* A frame that gets no ACK from us: bad FCS, filtered, or withheld because the RX queue is full. The
 * receiver is running. */
static void xp_frame(uint8_t kind, uint8_t flags, int8_t rssi)
{
    xp_rec_t r;
    xp_describe(&r, kind, (uint32_t)us_of(g.end_sample), rssi);
    r.flags = flags;
    r.delay_us = xp_us(xp.delay);
    xp_push(&r);
}

/* After send_ack() and rx_start(). */
static void xp_acked(void)
{
    if (xp.pending)
        xp_push(&xp.a);
    xp_describe(&xp.a, 'A', xp.t_us, xp.rssi);
    xp.a.late = xp.late;
    xp.a.done = xp.done;
    xp.a.slack_us = xp_us(xp.slack);
    xp.a.delay_us = xp_us(xp.delay);
    xp.a.flags = xp.sent;
    xp.late = xp.slack = 0;
    xp.done = 0;
    xp.window = sdr.diag.windows;
    xp.pending = true;
    xp.arm = xp_draw(XP_ARMS);
}

/* A bank of our frame was armed at t and plays n words. */
static inline void xp_bank(uint32_t k, uint32_t t, uint32_t n)
{
    if (k) {
        const int32_t d = (int32_t)(t - xp.bank_t - 6u * xp.bank_n - ESP_SDR_SEAM_CYCLES);
        const uint32_t size = (uint32_t)(d < 0 ? -d : d);
        if (size > xp.seam)
            xp.seam = size;
    } else {
        xp.seam = 0;
    }
    xp.bank_t = t;
    xp.bank_n = n;
}

static void xp_listen(uint32_t tx_us)
{
    xp.tx_us = tx_us;
    xp.attempt = g.act.attempts;
    xp.sfd = g.demod.stats.sfd;
    xp.bad_fcs = g.demod.stats.bad_fcs;
    xp.aborted = g.demod.stats.aborted;
    xp.other_ack = xp.other_frame = false;
    xp.best.n = 0;
    xp.best_us = 0;
    xp.listening = true;
}

/* The wait for the ACK is over. y: 'k' (g.end_sample is the end of the ACK), 'x', or 0 = find out. */
static void xp_listened(uint8_t y, int8_t rssi)
{
    if (!xp.listening)
        return;
    xp.listening = false;
    const rcp_tx_request_t *q = zb_txq_peek(&sdr.txq);
    xp_rec_t r = {.kind = 'D', .t_us = xp.tx_us, .slack_us = xp.attempt, .arm = xp.tx_arm, .seq = q->psdu[2],
                  .len = q->len, .done = xp.seam, .rssi = rssi, .energy = XP_NONE, .delay_us = xp.best_us,
                  .fcs = sdr.tx.retry_gap_us};
    /* Destination, or the low half of an extended one; it follows FCF, sequence and PAN. */
    r.addr = (uint16_t)(q->psdu[1] & 0x0Cu ? q->psdu[5] | q->psdu[6] << 8 : 0xFFFF);
    if (xp.best.n)
        r.energy = zb_energy_dbm(&xp.best, &sdr_cal);
    if (y == 'k') {
        r.lqi = g.lqi;
        r.late = (int32_t)(cycle_of(g.end_sample) - 352u * CYC_US - xp.tx_end) / (int32_t)CYC_SAMPLE;
    }
    if (!y)
        y = g.demod.stats.bad_fcs != xp.bad_fcs || g.demod.stats.aborted != xp.aborted ? 'b'
            : xp.other_ack                                                          ? 'm'
            : xp.other_frame                                                        ? 'o'
            : g.demod.stats.sfd != xp.sfd                                           ? 's'
            : xp.best.n && r.energy > -72                                           ? 'e'
                                                                                    : 'q';
    r.flags = y;
    xp_push(&r);
}

/* End of a receive block that was not cut short. e: its energy, or NULL. end: its last sample + 1. */
static void xp_block_work(const zb_energy_t *e, uint32_t end)
{
    if (e && !e->n)
        e = NULL;
    if (xp.pending) {
        xp.pending = false;
        if (e && sdr.diag.windows == xp.window)
            xp.a.energy = zb_energy_dbm(e, &sdr_cal);
        xp_push(&xp.a);
    }
    if (xp.listening && e) {
        const int32_t at = (int32_t)(cycle_of(end) - xp.tx_end);
        if (at < 192 * (int32_t)CYC_US || at > 864 * (int32_t)CYC_US)
            return;
        const uint32_t p = zb_energy_power(e);
        if (!xp.best.n || p > xp.most) {
            xp.most = p;
            xp.best = *e;
            xp.best_us = xp_us(at);
        }
    }
}

static inline void xp_block(const zb_energy_t *e, uint32_t end)
{
    if (xp.pending || xp.listening)
        xp_block_work(e, end);
}
#endif

/* ---- waveform jobs for core 0 -------------------------------------------------------------- */

static void post_job(job_kind_t kind, const uint8_t *ack)
{
    uint32_t i;
    g.job_id++; /* also when it cannot be posted: what is in the bank is not what we want */
    if (!zb_spsc_can_push(&sdr.jobs, &i)) {
        sdr.diag.job_overflow++;
        g.job = JOB_NONE;
        return;
    }
    sdr_job_t *j = &sdr.job_slot[i];
    if (kind == JOB_ACK)
        (void)zb_mod_init(&j->mod, &sdr.wave, ack, ZB_ACK_LEN);
    else
        j->mod = g.tx_mod;
    j->id = g.job_id;
    j->fresh = g.bank_dirty;
    g.bank_dirty = false;
    g.job = kind;
    zb_spsc_push(&sdr.jobs);
    wake(sdr.render_task);
}

static void want_ack(uint8_t seq, bool fp)
{
    if (g.job == JOB_ACK && g.job_seq == seq && g.job_fp == fp)
        return;
    uint8_t ack[ZB_ACK_LEN];
    zb_mac_build_ack(ack, seq, fp);
    g.job_seq = seq;
    g.job_fp = fp;
    post_job(JOB_ACK, ack);
}

static inline bool bank_ready(void)
{
    return g.job != JOB_NONE &&
           atomic_load_explicit(&sdr.job_done, memory_order_acquire) == g.job_id;
}

/* ---- capture -------------------------------------------------------------------------------- */

static void rx_stop(void)
{
    if (!g.capturing)
        return;
    REG_WRITE(CTRL, 0);
    REG_WRITE(USAGE, g.usage_saved);
    g.capturing = false;
    atomic_store_explicit(&sdr.rssi.valid, 0u, memory_order_release);
    zb_demod_reset(&g.demod); /* may call on_event with ABORT */
}

/* Bank (owned by the CPU) will next be switched off around sample `end`, which is on the block grid, so
 * the marks never cross the end of the ring. */
static void mark(unsigned bank, uint32_t end)
{
    uint32_t *w = sdr_bank(bank) + (end & (RING - 1u));
    for (unsigned k = 0; k < MARKS; k++)
        w[k] = SENTINEL;
    g.mark_at[bank] = end;
    g.marked[bank] = true;
}

static uint32_t grid_after(uint32_t s, uint32_t step)
{
    uint32_t t = (s & ~(step - 1u)) + step;
    return t - s < step / 4u ? t + step : t;
}

static void rx_start(void)
{
    if (g.capturing)
        return;
    (void)esp_sdr_rx_gain_refresh_after(20);
    irq_off();
    g.usage_saved = REG_READ(USAGE);
    g.usage_base = g.usage_saved & ~USAGE_M;
    REG_WRITE(CTRL, 0);
    REG_WRITE(CONFIG, CONFIG_IQ);
    g.active = 2;
    REG_WRITE(USAGE, g.usage_base | (1u << (USAGE_S + g.active)));
    REG_WRITE(CTRL, CAPTURE_RUN);
    g.c0 = cycles();
    const uint32_t at = REG_READ(INDEX) & (RING - 1u);
    g.us0 = (uint64_t)esp_timer_get_time();
    g.s0 = ((g.from + 2u * RING) & ~(RING - 1u)) | at;
    g.from = g.s0 + 4u; /* the word at the index may not have been written yet */
    g.target = grid_after(g.from, BLOCK);
    g.marked[2] = false;
    mark(1, g.target + BLOCK);
    g.nhist = 0;
    g.gain_bad = 0;
    g.started = g.c0;
    g.prev.count = 0;
    g.unmeasured = IDLE_ENERGY;
    g.capturing = true;
    sdr.diag.windows++;
}

/* Sum of the newest blocks, at least n samples if there are that many. False if there are not. */
static bool recent_energy(zb_energy_t *out, uint32_t n)
{
    zb_energy_reset(out);
    for (unsigned k = 0; k < g.nhist; k++) {
        zb_energy_merge(out, &g.hist[k]);
        if (out->n * ENERGY_STRIDE + n / 16u >= n) /* the edges are left out */
            return true;
    }
    return false;
}

static void publish_energy(void)
{
    const uint32_t q = atomic_load_explicit(&sdr.rssi.seq, memory_order_relaxed);
    atomic_store_explicit(&sdr.rssi.seq, q + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    sdr.rssi.e[0] = g.hist[0];
    if (g.nhist > 1u)
        sdr.rssi.e[1] = g.hist[1];
    else
        zb_energy_reset(&sdr.rssi.e[1]);
    atomic_store_explicit(&sdr.rssi.seq, q + 2u, memory_order_release);
    atomic_store_explicit(&sdr.rssi.valid, 1u, memory_order_release);
}

/* ---- transmitting ----------------------------------------------------------------------------- */

static inline void slack_count(int32_t us)
{
    unsigned bin;
    if (us < -ACK_MAX_LATE_US)
        bin = 0;
    else if (us < -ACK_LATE_US)
        bin = 1;
    else if (us < 0)
        bin = 2;
    else
        bin = us >= 90 ? 12u : 3u + (unsigned)us / 10u;
    sdr.diag.ack_slack[bin]++;
    if (us < sdr.stats.ack_slack_min_us)
        sdr.stats.ack_slack_min_us = us;
}

/* Front end to transmit, capture stopped. Holds the driver's lock until esp_sdr_dac_end(). */
static bool front_end_tx(int step)
{
    rx_stop();
    irq_off();
    (void)esp_sdr_tx_set_gain(step);
    const uint32_t t = cycles();
    if (esp_sdr_dac_begin(ESP_SDR_RATE_40MSPS) != 0)
        return false;
    const uint32_t cost = cycles() - t;
    if (cost > sdr.diag.front_end_max)
        sdr.diag.front_end_max = cost;
    return true;
}

/* Trigger 20 us after arming and wait for the end of the bank. The first sample leaves at arming. */
static inline void dac_trigger(uint32_t mode)
{
    esp_rom_delay_us(20);
    REG_WRITE(DAC, mode | BIT(19));
    REG_WRITE(DAC, mode);
}

static inline bool dac_wait(uint32_t since, uint32_t limit)
{
    while (!(REG_READ(DAC) & BIT(18)))
        if (cycles() - since > limit)
            return false;
    return true;
}

#ifndef CONFIG_SDR_RADIO_LINK_EXP /* there the arm says which step */
static int current_step(int8_t dbm)
{
    return sdr_tx_step(dbm == RCP_TX_POWER_DEFAULT
                           ? (int)atomic_load_explicit(&sdr.tx_dbm, memory_order_relaxed)
                           : dbm);
}
#endif

/*
 * Send the ACK for the frame that ended at sample `end`. Leaves the capture stopped.
 * UNVERIFIED-HW: the start instant on air (receive and DAC pipeline delays, CONFIG_SDR_RADIO_ACK_TRIM_CYCLES)
 * and that a real sender accepts the ACK. The slack was measured with CONFIG_SDR_RADIO_ACK_SELFTEST.
 */
static bool send_ack(uint8_t seq, bool fp, uint32_t end)
{
    const uint32_t due = cycle_of(end) + ZB_TURNAROUND_US * CYC_US - CONFIG_SDR_RADIO_ACK_TRIM_CYCLES;
    const uint32_t last = due + ACK_MAX_LATE_US * CYC_US;
#ifdef CONFIG_SDR_RADIO_LINK_EXP
    if (g.tuned == 13u) {
        rx_stop();
        sdr_exp.refused++;
        sdr.stats.ack_suppressed++;
        return false;
    }
    /* due stays nominal: slack, lateness and the wait for the bank do not depend on the arm. */
    const xp_arm_t arm = sdr_exp_arms[xp.arm];
    const uint32_t fire = due + (uint32_t)(arm.off_us * (int32_t)CYC_US);
#endif
    want_ack(seq, fp); /* normally a no-op: ordered while the frame was arriving */
#ifdef CONFIG_SDR_RADIO_LINK_EXP
    if (arm.flags & XP_SHORT_LEAD)
        while ((int32_t)(fire - XP_LEAD_US * CYC_US - cycles()) > 0) {
        }
#endif
    if (!front_end_tx(XP_OR(arm.step, current_step(RCP_TX_POWER_DEFAULT)))) {
        sdr.stats.ack_suppressed++;
        sdr.diag.ack_fault++;
        return false;
    }
    while (!bank_ready() && (int32_t)(last - cycles()) > 0) {
    }
    const int32_t slack = (int32_t)(due - cycles());
    const bool ready = bank_ready(), intime = slack >= -ACK_MAX_LATE_US * (int32_t)CYC_US;
    XP(xp.slack = slack;)
    slack_count(slack / (int32_t)CYC_US);
    bool sent = false;
    if (ready && intime) {
        const uint32_t mode = BIT(31) | (ZB_TX_SPS * ZB_PPDU_SYMBOLS(ZB_ACK_LEN) + 2u * ZB_MOD_TAIL
                                         XP(+ (arm.flags & XP_LONG_TAIL ? XP_TAIL_PAD : 0u)));
        REG_WRITE(USAGE, (REG_READ(USAGE) & ~USAGE_M) | (1u << USAGE_S));
        REG_WRITE(DAC, 0);
        while ((int32_t)(XP_OR(fire, due) - cycles()) > 0) {
        }
        const uint32_t t = cycles();
        REG_WRITE(DAC, mode);
        dac_trigger(mode);
        sent = dac_wait(t, 500u * CYC_US);
        XP(xp.done = cycles() - t; xp.late = (int32_t)(t - fire);)
    }
    esp_sdr_dac_end();
    if (sent) {
        sdr.stats.ack_sent++;
        if (slack < -ACK_LATE_US * (int32_t)CYC_US)
            sdr.stats.ack_late++;
    } else {
        sdr.stats.ack_suppressed++;
        if (!ready)
            sdr.diag.ack_not_staged++;
        else if (intime)
            sdr.diag.ack_fault++;
    }
    return sent;
}

/*
 * Play the frame in g.tx_mod. Bank 0 is staged; each following bank is rendered into the next physical
 * bank while its predecessor plays. Restarts the capture. *end_us: air time of the end of the frame.
 * UNVERIFIED-HW: physical order 0, 1, 2, 0, ... (bring-up and the reference play 2, 1, 0, 2, ...) and
 * rendering one bank ahead only: 384 us play, about 20 + 215 us of work.
 */
static bool send_frame(const rcp_tx_request_t *q, bool timed, uint32_t *end_us)
{
    const uint32_t banks = zb_mod_bank_count(&g.tx_mod, SDR_SYMS_PER_BANK);
    zb_mod_bank_t b = zb_mod_bank(&g.tx_mod, SDR_SYMS_PER_BANK, SDR_DAC_SEAM, 0);
#ifdef CONFIG_SDR_RADIO_LINK_EXP
    if (g.tuned == 13u) {
        sdr_exp.refused++;
        *end_us = now_us();
        return false;
    }
    xp.tx_arm = xp_draw(XP_ARMS);
#endif
    bool ok = front_end_tx(XP_OR(sdr_exp_arms[xp.tx_arm].step, current_step(q->tx_power_dbm)));
    if (!ok) {
        sdr.diag.tx_dac_fault++;
        rx_start();
        *end_us = now_us();
        return false;
    }
    const uint32_t base = REG_READ(USAGE) & ~USAGE_M;
    uint32_t mode = BIT(31) | b.count;
    REG_WRITE(USAGE, base | (1u << USAGE_S));
    REG_WRITE(DAC, 0);
    if (timed) {
        const int32_t ahead = (int32_t)(q->sfd_at_us - ZB_SHR_US - now_us());
        const uint32_t due = cycles() + (uint32_t)(ahead > 0 ? ahead : 0) * CYC_US;
        while ((int32_t)(due - cycles()) > 0) {
        }
    }
    uint32_t t = cycles();
    REG_WRITE(DAC, mode);
    const uint64_t begin_us = (uint64_t)esp_timer_get_time();
    for (uint32_t k = 0;; k++) {
        dac_trigger(mode);
        XP(xp_bank(k, t, mode & 0x3fffu);)
        uint32_t next = 0;
        if (k + 1u < banks) {
            const uint32_t r = cycles();
            b = zb_mod_bank(&g.tx_mod, SDR_SYMS_PER_BANK, SDR_DAC_SEAM, k + 1u);
            zb_mod_render(&g.tx_mod, b.pos, sdr_bank((k + 1u) % 3u), b.count);
            next = base | (1u << (USAGE_S + (k + 1u) % 3u));
            mode = BIT(31) | b.count;
            const uint32_t cost = cycles() - r;
            if (cost > sdr.diag.tx_render_max)
                sdr.diag.tx_render_max = cost;
            if (REG_READ(DAC) & BIT(18)) { /* a hole longer than SDR_DAC_SEAM: nobody can decode this */
                ok = false;
                sdr.diag.tx_render_late++;
                break;
            }
        }
        if (!dac_wait(t, 130000u)) {
            ok = false;
            sdr.diag.tx_dac_fault++;
            break;
        }
        if (k + 1u >= banks)
            break;
        REG_WRITE(USAGE, next);
        REG_WRITE(DAC, 0);
        t = cycles();
        REG_WRITE(DAC, mode);
    }
    t = cycles();
    esp_sdr_dac_end();
    rx_start();
    t = cycles() - t;
    if (t > sdr.diag.rx_back_max)
        sdr.diag.rx_back_max = t;
    XP(xp.tx_end = xp.bank_t + (xp.bank_n - 2u * ZB_MOD_TAIL) * 6u;)
    if (banks > 3u)
        g.bank_dirty = true;
    g.report.timestamp_us = begin_us + ZB_SHR_US;
    *end_us = (uint32_t)begin_us + g.tx_mod.symbols * ZB_SYMBOL_US;
    sdr.stats.tx_attempts += ok;
    return ok;
}

#ifdef CONFIG_SDR_RADIO_ACK_SELFTEST
/*
 * Bench test, one board: replaces received samples by a synthetic frame to our own address that asks for an
 * ACK. Demodulation, staging, front-end switch and the ACK on air are real; what the antenna picks up is not
 * used meanwhile. Active while the short address is 0x5A5A, never on channel 13.
 */
static struct {
    uint32_t (*sym)[256];
    uint32_t start, symbols, us, seq;
    bool on;
    uint8_t ppdu[133];
} fake;

static void fake_init(void)
{
    static const uint8_t half_sine[17] = {0, 20, 38, 56, 71, 83, 92, 98, 100, 98, 92, 83, 71, 56, 38, 20, 0};
    fake.sym = heap_caps_malloc(16u * 256u * 4u, MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT | MALLOC_CAP_8BIT);
    for (unsigned s = 0; fake.sym && s < 16u; s++)
        for (unsigned t = 0; t < 256u; t++) {
            const uint32_t c = zb_chip_seq(s);
            const unsigned i = t / 16u * 2u, q = t < 8u ? 31u : (t - 8u) / 16u * 2u + 1u;
            fake.sym[s][t] = zb_port_rx_word((c >> (31u - i) & 1u ? 1 : -1) * half_sine[t % 16u],
                                             (c >> (31u - q) & 1u ? 1 : -1) * half_sine[(t + 8u) % 16u],
                                             CONFIG_SDR_RADIO_RX_GAIN);
        }
}

static void fake_next(void)
{
    static const uint8_t lengths[4] = {12, 12, 40, 127};
    if (!fake.sym || fake.on || g.tx_active || g.cfg.short_addr != 0x5A5Au || g.tuned == 13u ||
        now_us() - fake.us < 20000u || zb_demod_in_frame(&g.demod))
        return;
    const uint8_t len = lengths[fake.seq & 3u];
    uint8_t *p = fake.ppdu + 6;
    memset(fake.ppdu, 0, sizeof fake.ppdu);
    fake.ppdu[4] = 0xA7;
    fake.ppdu[5] = len;
    p[0] = len == 12 ? 0x63 : 0x61; /* Data Request, else data; ACK request, PAN id compression */
    p[1] = 0x88;
    p[2] = (uint8_t)fake.seq++;
    p[3] = (uint8_t)g.cfg.pan_id;
    p[4] = (uint8_t)(g.cfg.pan_id >> 8);
    p[5] = p[6] = 0x5A;
    p[7] = 1;
    p[9] = 4;
    zb_psdu_set_fcs(p, len);
    fake.symbols = 2u * (6u + len);
    fake.start = g.from + 2048u + (rng(NULL) & 1023u);
    fake.us = now_us();
    fake.on = true;
}

static const uint32_t *fake_input(const uint32_t *w, uint32_t first, uint32_t *n)
{
    if (!fake.on)
        return w;
    const int32_t at = (int32_t)(first - fake.start);
    if (at < 0) {
        if (*n > (uint32_t)-at)
            *n = (uint32_t)-at;
        return w;
    }
    const uint32_t s = (uint32_t)at / 256u, t = (uint32_t)at % 256u;
    if (s >= fake.symbols) {
        fake.on = false;
        return w;
    }
    if (*n > 256u - t)
        *n = 256u - t;
    return fake.sym[(unsigned)(fake.ppdu[s / 2u] >> (s & 1u) * 4u) & 15u] + t;
}
#endif

/* ---- receiving -------------------------------------------------------------------------------- */

static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
/* No default: one more label moves the branches of this function (compared in the object file), and its
 * timing can only be measured on a board. firmware/warnings/README.md, "Exceptions". */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wswitch-default"
    switch (ev->kind) {
    case ZB_DEMOD_EV_SFD:
        g.sfd_sample = ev->sample;
        sdr.diag.sfd++;
        if (g.job != JOB_ACK) /* a data frame is staged: get the fixed part of an ACK back at once */
            want_ack(g.job_seq, g.job_fp);
        break;
    case ZB_DEMOD_EV_PHR:
        zb_mac_rx_begin(&g.rx, &g.cfg, ev->len);
        break;
    case ZB_DEMOD_EV_BYTE: {
        g.psdu[ev->index] = ev->value;
        (void)zb_mac_rx_byte(&g.rx, ev->value);
        const zb_mac_hdr_t *h = &g.rx.hdr;
        if ((h->have & ZB_HAVE_SEQ) && h->ack_request && g.rx.v.ack != ZB_DECISION_NO)
            want_ack(h->seq, g.rx.v.fp);
        break;
    }
    case ZB_DEMOD_EV_END:
        g.end_sample = ev->sample;
        g.fcs_ok = ev->fcs_ok;
        g.lqi = ev->lqi;
        g.len = ev->len;
        g.ended = true;
        return false; /* handle it now, not after the rest of the block */
    case ZB_DEMOD_EV_ABORT:
        sdr.diag.aborted++;
        break;
    }
#pragma GCC diagnostic pop
    return true;
}

static zb_mac_tx_event_t tx_event(zb_mac_tx_ev_kind_t kind, uint32_t t)
{
    return (zb_mac_tx_event_t){.kind = kind, .now_us = t, .carrier = zb_demod_in_frame(&g.demod)};
}

/* Power of the last 1024 samples or so of the frame: the previous block, which its bank still holds, and
 * the frame's part of the current run. Measured after the ACK, not while the frame arrives. */
static int8_t frame_rssi(const uint32_t *run, uint32_t run_first)
{
    zb_energy_t e;
    zb_energy_reset(&e);
    uint32_t n = g.prev.count < BLOCK ? g.prev.count : BLOCK;
    const int32_t inside = (int32_t)(g.prev.first + g.prev.count - g.sfd_sample);
    if (inside < (int32_t)n)
        n = inside > 0 ? (uint32_t)inside : 0u;
    const uint32_t from = g.prev.first + g.prev.count - n, at = from & (RING - 1u);
    if (n > RING - at)
        n = RING - at;
    if (n > 64u)
        zb_energy_add(&e, sdr_bank(g.prev.bank) + at + 8u, n - 12u, ENERGY_STRIDE);
    const int32_t rest = (int32_t)(g.end_sample - run_first);
    if (rest > 24 || (rest > 12 && !e.n))
        zb_energy_add(&e, run + 8, (uint32_t)rest - 8u, ENERGY_STRIDE);
    return e.n ? zb_energy_dbm(&e, &sdr_cal) : ZB_DBM_INVALID;
}

/* The frame announced by END. run: the words being fed, whose first sample is run_first.
 * Returns true if an ACK was (or should have been) sent, which ends the capture. */
static bool frame_end(const uint32_t *run, uint32_t run_first)
{
    g.ended = false;
    const int32_t delay = (int32_t)(cycles() - cycle_of(g.end_sample));
    const uint32_t delay_us = delay > 0 ? (uint32_t)delay / CYC_US : 0u;
    sdr.diag.end_delay_n++;
    sdr.diag.end_delay_sum += delay_us;
    if (delay_us > sdr.diag.end_delay_max)
        sdr.diag.end_delay_max = delay_us;
    XP(xp.delay = delay;)
    const zb_mac_verdict_t v = *zb_mac_rx_end(&g.rx, g.fcs_ok);
    if (!g.fcs_ok) {
        sdr.stats.rx_bad_fcs++;
        XP(xp_frame('B', 0, XP_NONE);)
        return false;
    }
    sdr.stats.rx_good++;
    const uint8_t seq = g.rx.hdr.seq;
    const uint64_t sfd_us = us_of(g.sfd_sample);
    bool deliver = v.accept == ZB_DECISION_YES, ack = v.ack == ZB_DECISION_YES, acked = false;
    uint32_t slot = 0;
    if (!deliver && !v.is_ack) {
        sdr.stats.rx_filtered++;
        XP(xp_frame('F', g.rx.hdr.ack_request, frame_rssi(run, run_first));)
    }
    XP(if (!v.is_ack) xp.other_frame = true;)
    if ((deliver || ack) && !zb_spsc_can_push(&sdr.rx_ring, &slot)) {
        sdr.stats.rx_dropped++; /* no ACK either: the sender will repeat it */
        XP(if (ack) xp_frame('A', 2, frame_rssi(run, run_first));)
        deliver = ack = false;
    }
    if (ack) {
        XP(xp.t_us = (uint32_t)us_of(g.end_sample);)
        acked = send_ack(seq, v.fp, g.end_sample);
        XP(xp.sent = acked;)
    }
    if (!deliver && !v.is_ack)
        return ack;
    const int8_t rssi = frame_rssi(run, run_first);
    XP(xp.rssi = rssi;)
    if (deliver) {
        rcp_rx_frame_t *f = &sdr.rx_slot[slot];
        f->timestamp_us = sfd_us;
        f->flags = acked && v.fp ? RCP_RX_FLAG_ACKED_FP : 0u;
        f->rssi_dbm = rssi;
        f->lqi = g.lqi;
        f->channel = g.tuned;
        f->len = g.len;
        memcpy(f->psdu, g.psdu, g.len);
        zb_spsc_push(&sdr.rx_ring);
        wake(sdr.host_task);
    }
    if (v.is_ack && g.tx_active && g.act.kind == ZB_TX_DO_LISTEN_ACK) {
        zb_mac_tx_event_t e = tx_event(ZB_TX_EV_ACK, (uint32_t)us_of(g.end_sample));
        e.ack_seq = seq;
        e.ack_fp = g.rx.hdr.frame_pending;
        g.act = zb_mac_tx_event(&sdr.tx, &e);
        if (g.act.kind == ZB_TX_DO_COMPLETE) {
            g.report.ack_rssi_dbm = rssi;
            g.report.ack_lqi = g.lqi;
            g.report.timestamp_us = sfd_us;
            XP(xp_listened('k', rssi);)
        }
        XP(xp.other_ack = true;)
    }
    return ack;
}

/* Feed one contiguous run. True: a frame ended and the capture was stopped for its ACK. */
static bool feed(const uint32_t *w, uint32_t n, uint32_t first)
{
    for (uint32_t k = 0; k < n;) {
        const uint32_t used = zb_demod_feed(&g.demod, w + k, n - k, first + k);
        k += used;
        if (g.ended) {
            if (frame_end(w, first))
                return true;
        } else if (!used) {
            break; /* cannot happen; never loop on it */
        }
    }
    return false;
}

static void restart(void)
{
    rx_stop();
    rx_start();
}

/*
 * Wait for the next block, switch banks, process. The block is planned to end on the 1024-sample grid,
 * or just after the end of the frame being received. It really ends where the engine changed banks: a
 * few samples after the write to USAGE. Sentinels placed one visit ahead show the exact spot, and the
 * block is fed up to there, so no sample is lost or moved. If we were late (the demodulator may take
 * longer than a block at a preamble) the block is simply longer.
 */
static void rx_block(bool demodulate)
{
    uint32_t target = g.target, end;
    if (demodulate && zb_demod_frame_end(&g.demod, &end)) {
        const int32_t d = (int32_t)(end + ZB_DEMOD_LOOKAHEAD - g.from);
        const uint32_t cut = g.from + (uint32_t)(d < 32 ? 32 : d);
        if ((int32_t)(cut - target) < 0)
            target = cut;
    }
    const uint32_t want = target - g.from;

    /* Lapped? The index alone cannot tell, the clock can. */
    const uint32_t entered = cycles();
    const uint32_t behind = (entered - cycle_of(g.from)) / CYC_SAMPLE;
    if ((int32_t)(entered - cycle_of(g.from)) > 0 && behind > OVERRUN_SAMPLES) {
        sdr.stats.rx_overruns++;
        restart();
        return;
    }
    for (;;) {
        /* An index just before g.from reads as a nearly full ring. It is what a dead engine shows. */
        const uint32_t have = (REG_READ(INDEX) - g.from) & (RING - 1u);
        if (have >= want && have < RING - 64u)
            break;
        if (cycles() - entered > want * CYC_SAMPLE + 300u * CYC_US) {
            sdr.diag.capture_stalls++;
            restart();
            return;
        }
    }

    beat(); /* not before: a capture engine that stays dead must end in a watchdog restart */

    const unsigned bank = g.active, next = 3u - bank;
    REG_WRITE(USAGE, g.usage_base | (1u << (USAGE_S + next)));
    const uint32_t switched = cycles();
    const uint32_t late = ((REG_READ(INDEX) - g.from) & (RING - 1u)) - want;
    uint32_t *const words = sdr_bank(bank);
    /* Without a sentinel: the split lies within 3 samples before or 1 after the index just read. Leave
     * those out; the demodulator bridges announced gaps of up to 16 samples. */
    uint32_t extra = late > 3u ? late - 3u : 0u, gap = late + 2u - extra;
    if (g.marked[bank] && g.mark_at[bank] == target && late < MARKS) {
        const uint32_t *tail = words + (target & (RING - 1u));
        /* The engine goes on for up to 5 samples in the old bank: let the last one arrive. */
        while (cycles() - switched < 6u * CYC_SAMPLE) {
        }
        uint32_t n = 0;
        while (n < MARKS && tail[n] != SENTINEL)
            n++;
        if (n > late + 1u || n + 3u < late)
            sdr.diag.seam_bad++;
        else {
            extra = n;
            gap = 0;
        }
    }
    /* The short block after a cut at a frame end is late by design; count full ones only. */
    if (want > BLOCK * 3u / 4u) {
        if (late > sdr.diag.lag_max)
            sdr.diag.lag_max = late;
        if (late > MARKS)
            sdr.diag.late_blocks++;
    }

    const uint32_t count = want + extra, first = g.from;
    g.active = next;
    g.from = first + count + gap;
    /* Short blocks once the length of a frame is known. The grid keeps the next ends predictable. */
    const uint32_t step = demodulate && zb_demod_frame_end(&g.demod, &end) ? FRAME_BLOCK : BLOCK;
    g.target = grid_after(g.from, step);
    /* This bank is next switched off at the end of the block after the coming one. */
    if (((g.target + step - first) & (RING - 1u)) >= count) /* not over samples still to be read */
        mark(bank, g.target + step);
    else
        g.marked[bank] = false;
    const uint32_t gain = zb_port_rx_gain(words[(first + count / 2u) & (RING - 1u)]);

    /* Energy is for CCA, scan and RSSI requests. Not inside a frame: every cycle counts for its ACK. */
    zb_energy_t e;
    bool measure = !demodulate || g.tx_active || ++g.unmeasured >= IDLE_ENERGY;
    if (measure && demodulate && zb_demod_in_frame(&g.demod))
        measure = false;
    if (measure)
        zb_energy_reset(&e);
    for (uint32_t k = 0; k < count;) {
        const uint32_t at = (first + k) & (RING - 1u);
        uint32_t n = count - k < RING - at ? count - k : RING - at;
        const uint32_t *w = words + at;
#ifdef CONFIG_SDR_RADIO_ACK_SELFTEST
        if (demodulate)
            w = fake_input(w, first + k, &n);
#endif
        const uint32_t fed = cycles();
        const bool stopped = demodulate && feed(w, n, first + k);
        sdr.diag.feed_cycles16 += (cycles() - fed) / 16u;
        if (stopped) {
            rx_start(); /* the rest of the block is from before our ACK */
            XP(xp_acked();)
            return;
        }
        /* Without a sentinel the split is known to a few samples only, and one stale word can outweigh
         * all the noise in a block: leave the edges out. */
        const uint32_t skip = k ? 0u : 8u;
        if (measure && demodulate && zb_demod_in_frame(&g.demod))
            measure = false;
        if (measure && n > 32u)
            zb_energy_add(&e, words + at + skip, n - skip - 4u, ENERGY_STRIDE);
        k += n;
    }
    if (measure) {
        for (unsigned k = HIST - 1u; k; k--)
            g.hist[k] = g.hist[k - 1u];
/* clang cannot see that measure only ever goes from true to false after e was reset. Initialising e
 * always would add stores to every block inside a frame: not without a measurement on a board
 * (firmware/warnings/README.md, "Exceptions"). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wconditional-uninitialized"
#endif
        g.hist[0] = e;
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
        if (g.nhist < HIST)
            g.nhist++;
        publish_energy();
        g.unmeasured = 0;
    } else {
        g.nhist = 0; /* only consecutive blocks count */
    }
    XP(xp_block(measure ? &e : NULL, first + count);)
    g.prev.bank = bank;
    g.prev.first = first;
    g.prev.count = count;

    sdr.diag.blocks++;
    sdr.diag.samples16 += count / 16u;
    const uint32_t cost = cycles() - switched;
    if (cost > sdr.stats.block_cycles_max)
        sdr.stats.block_cycles_max = cost;
    sdr.diag.block_cycles16 += cost / 16u;

    if (first - g.s0 > (1u << 20)) { /* keep the clock conversion within 32 bits */
        g.s0 += 1u << 20;
        g.c0 += (1u << 20) * CYC_SAMPLE;
        g.us0 += (1u << 20) / 16u;
    }

    /* A forced gain is sometimes lost (esp_sdr_rx.c). The samples carry the index in use. */
    g.gain_bad = gain == CONFIG_SDR_RADIO_RX_GAIN ? 0 : g.gain_bad + 1u;
    /* Not while a transmit job is open: stopping the capture there would lose the peer's ACK. */
    if (g.gain_bad > 2u && !g.tx_active && !zb_demod_in_frame(&g.demod) && now_us() - g.regain_us > 100000u) {
        g.regain_us = now_us();
        sdr.diag.gain_lost++;
        rx_stop();
        (void)esp_sdr_rx_gain_refresh_after(0);
        rx_start();
    } else if (CONFIG_SDR_RADIO_RX_WINDOW_MS && !g.tx_active && !zb_demod_in_frame(&g.demod) &&
               cycles() - g.started > CONFIG_SDR_RADIO_RX_WINDOW_MS * 1000u * CYC_US) {
        restart();
    }
}

/* Synthesizer to a channel, receiver stopped. About 4 ms, interrupts enabled as in bring-up. */
static bool tune(uint8_t channel)
{
    if (g.tuned == channel)
        return true;
    rx_stop();
    irq_on();
    g.tuned = 0;
    for (unsigned k = 0; k < TUNE_TRIES && !g.tuned; k++) {
        const uint32_t t = now_us();
        const int err = esp_sdr_set_freq(ZB_CHANNEL_MHZ(channel));
        const uint32_t took = now_us() - t;
        if (took > sdr.diag.tune_us_max)
            sdr.diag.tune_us_max = took;
        /* Neither -ERANGE (VCO outside its window) nor a calibration that timed out, which the driver
         * reports as success, tells where we are: do not transmit there, tune again. */
        const bool slow = took > TUNE_SLOW_US;
        sdr.diag.tune_errors += err != 0;
        sdr.diag.tune_slow += slow;
        if (!err && (!slow || k + 1u == TUNE_TRIES))
            g.tuned = channel;
    }
    return g.tuned != 0;
}

/* ---- transmit scheduling ------------------------------------------------------------------------ */

static void push_result(const rcp_tx_result_t *r)
{
    uint32_t i;
    if (!zb_spsc_can_push(&sdr.result_ring, &i)) {
        sdr.diag.result_overflow++;
        return;
    }
    sdr.result_slot[i] = *r;
    zb_spsc_push(&sdr.result_ring);
    wake(sdr.host_task);
}

/* Report the oldest frame and remove it from the queue. */
static void tx_finish(rcp_tx_status_t status)
{
    const rcp_tx_request_t *q = zb_txq_peek(&sdr.txq);
    g.report.tid = q->tid;
    g.report.status = status;
    g.report.channel = q->channel;
    push_result(&g.report);
    zb_txq_pop(&sdr.txq);
    g.tx_active = false;
    g.report = (rcp_tx_result_t){0};
    g.act = (zb_mac_tx_action_t){.kind = ZB_TX_DO_IDLE};
}

static void tx_complete(void)
{
    const rcp_tx_request_t *q = zb_txq_peek(&sdr.txq);
    g.report.attempts = g.act.attempts;
    g.report.acked = g.act.acked;
    g.report.ack_seq = q->psdu[2];
    g.report.ack_fp = g.act.ack_fp;
    sdr.stats.tx_ok += g.act.status == RCP_TX_OK;
    sdr.stats.tx_no_ack += g.act.status == RCP_TX_NO_ACK;
    sdr.stats.tx_cca_failure += g.act.status == RCP_TX_CCA_FAILURE;
    if (q->channel_epoch == (uint8_t)atomic_load_explicit(&sdr.epoch, memory_order_acquire))
        g.home = q->rx_channel_after;
    tx_finish(g.act.status);
}

static void tx_abort_all(void)
{
    if (g.tx_active) {
        XP(xp_listened('x', XP_NONE);)
        const zb_mac_tx_event_t e = tx_event(ZB_TX_EV_ABORT, now_us());
        g.report.attempts = zb_mac_tx_event(&sdr.tx, &e).attempts;
        tx_finish(RCP_TX_ABORTED);
    }
    while (zb_txq_peek(&sdr.txq))
        tx_finish(RCP_TX_ABORTED);
}

static void tx_begin(void)
{
    uint32_t i;
    const rcp_tx_request_t *q = zb_txq_peek(&sdr.txq);
    if (!q || !zb_spsc_can_push(&sdr.result_ring, &i))
        return;
    if (q->channel != g.tuned) {
        if (zb_demod_in_frame(&g.demod))
            return; /* let it finish; we come back after the next block */
        if (!tune(q->channel)) {
            tx_finish(RCP_TX_FAILED);
            return;
        }
    }
    (void)zb_mod_init(&g.tx_mod, &sdr.wave, q->psdu, q->len);
    if (g.job == JOB_DATA)
        g.job = JOB_NONE; /* an earlier frame */
    g.report = (rcp_tx_result_t){0};
    g.tx_active = true;
#if defined(CONFIG_SDR_RADIO_LINK_EXP) && CONFIG_SDR_RADIO_LINK_EXP_MODE == 3
    if (q->psdu[0] & 0x20u) /* asks for an ACK: one gap for all its attempts */
        sdr.tx.retry_gap_us = sdr_exp_gaps[xp_draw(XP_GAPS)];
#endif
    g.act = zb_mac_tx_start(&sdr.tx, q, now_us());
}

/* Order the first bank of the frame. True once it is in the DAC bank. */
static bool stage(void)
{
    if (g.job != JOB_DATA)
        post_job(JOB_DATA, NULL);
    return bank_ready();
}

/* Do what the state machine asks until it has to wait for time, samples or the renderer. */
static void tx_drive(void)
{
    while (g.tx_active) {
        const rcp_tx_request_t *q = zb_txq_peek(&sdr.txq);
        const uint32_t t = now_us();
        const bool carrier = zb_demod_in_frame(&g.demod);
        zb_mac_tx_event_t e = tx_event(ZB_TX_EV_TICK, t);
        switch (g.act.kind) {
        case ZB_TX_DO_IDLE: return;
        case ZB_TX_DO_WAIT:
            if (!carrier && (int32_t)(g.act.at_us - t) < STAGE_AHEAD_US)
                (void)stage();
            if ((int32_t)(g.act.at_us - t) > 0)
                return;
            g.act = zb_mac_tx_event(&sdr.tx, &e);
            break;
        case ZB_TX_DO_CCA:
            e.kind = ZB_TX_EV_CCA;
            if (!carrier) {
                zb_energy_t sum;
                const bool staged = stage();
                if (!recent_energy(&sum, ZB_RX_US(ZB_CCA_US)) || !staged)
                    return;
                e.energy_dbm = zb_energy_dbm(&sum, &sdr_cal);
            }
            sdr.stats.cca_busy += carrier || (sdr.tx.cca_threshold_dbm != ZB_DBM_INVALID &&
                                              e.energy_dbm > sdr.tx.cca_threshold_dbm);
            g.act = zb_mac_tx_event(&sdr.tx, &e);
            break;
        case ZB_TX_DO_TRANSMIT:
            if (!stage())
                return;
            e.kind = ZB_TX_EV_TX_DONE;
            e.ok = send_frame(q, q->timed && g.act.attempts == 0, &e.now_us);
            e.carrier = false;
            want_ack(g.job_seq, g.job_fp); /* ready for the frames that answer */
            g.act = zb_mac_tx_event(&sdr.tx, &e);
            XP(if (g.act.kind == ZB_TX_DO_LISTEN_ACK) xp_listen(e.now_us);)
            break;
        case ZB_TX_DO_LISTEN_ACK:
            g.act = zb_mac_tx_event(&sdr.tx, &e);
            if (g.act.kind == ZB_TX_DO_LISTEN_ACK)
                return;
            XP(xp_listened(0, XP_NONE);)
            break;
        case ZB_TX_DO_COMPLETE:
            tx_complete();
            return;
        default: /* an action that does not exist: ask again */
            break;
        }
    }
}

/* ---- commands and energy scan ---------------------------------------------------------------- */

static void defaults(void)
{
    g.home = ZB_CHANNEL_MIN;
    g.cfg = (zb_mac_rx_cfg_t){.pan_id = 0xFFFF, .short_addr = 0xFFFE, .srcmatch = &sdr.match};
}

static void idle_wait(void)
{
    irq_on();
    beat();
    (void)ulTaskNotifyTake(pdTRUE, 1);
}

static bool command_waiting(void)
{
    return atomic_load_explicit(&sdr.cmd.posted, memory_order_acquire) !=
           atomic_load_explicit(&sdr.cmd.done, memory_order_relaxed);
}

static void disable(void)
{
    tx_abort_all();
    rx_stop();
    g.enabled = false;
    atomic_store_explicit(&sdr.scan.state, SDR_SCAN_IDLE, memory_order_release);
}

/* Carry out a waiting command if this is a moment for it: nothing on air, and for anything but
 * switching off, no transmission in progress and no frame arriving. */
static void command(void)
{
    if (!command_waiting())
        return;
    const uint64_t arg = sdr.cmd.arg;
    const bool off = sdr.cmd.kind == SDR_CMD_RESET || (sdr.cmd.kind == SDR_CMD_ENABLE && !arg);
    if (!off && (g.tx_active || zb_demod_in_frame(&g.demod)))
        return;
    rcp_err_t r = RCP_OK;
    bool pause = false;
/* No default: one more label changes the code of this function (compared in the object file), and it
 * runs in the radio task. firmware/warnings/README.md, "Exceptions". */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wswitch-default"
    switch (sdr.cmd.kind) {
    case SDR_CMD_ENABLE:
        if ((arg != 0) == g.enabled)
            break;
        if (arg) {
            g.enabled = tune(g.home);
            r = g.enabled ? RCP_OK : RCP_ERR_FAILED;
        } else {
            disable();
        }
        break;
    case SDR_CMD_RESET:
        disable();
        defaults();
        break;
    case SDR_CMD_CHANNEL:
        g.home = (uint8_t)arg;
        if (g.enabled && !tune(g.home))
            r = RCP_ERR_FAILED;
        if (r == RCP_OK && g.enabled && g.cfg.rx_on)
            rx_start(); /* listening there when the op returns */
        break;
    case SDR_CMD_RX_ON: g.cfg.rx_on = arg != 0; break;
    case SDR_CMD_PAN: g.cfg.pan_id = (uint16_t)arg; break;
    case SDR_CMD_SHORT: g.cfg.short_addr = (uint16_t)arg; break;
    case SDR_CMD_EXT: g.cfg.ext_addr = arg; break;
    case SDR_CMD_PROMISC: g.cfg.promisc = (rcp_promisc_t)arg; break;
    case SDR_CMD_PAUSE:
        rx_stop();
        irq_on();
        pause = true;
        break;
    }
#pragma GCC diagnostic pop
    sdr.cmd.result = r;
    const uint32_t n = atomic_load_explicit(&sdr.cmd.posted, memory_order_relaxed);
    atomic_store_explicit(&sdr.cmd.done, n, memory_order_release);
    while (pause && atomic_load_explicit(&sdr.resume, memory_order_acquire) != n)
        idle_wait();
}

/* UNVERIFIED-HW: scan timing and values. */
static void scan(void)
{
    atomic_store_explicit(&sdr.scan.state, SDR_SCAN_RUNNING, memory_order_relaxed);
    zb_energy_t best, sum;
    uint32_t most = 0;
    zb_energy_reset(&best);
    if (tune(sdr.scan.channel)) {
        const uint32_t begin = now_us(), length = sdr.scan.ms * 1000u;
        do {
            rx_start();
            rx_block(false);
            if (recent_energy(&sum, ZB_RX_US(ZB_CCA_US))) {
                const uint32_t p = zb_energy_power(&sum);
                if (!best.n || p > most) {
                    most = p;
                    best = sum;
                }
            }
            command();
            if (atomic_load_explicit(&sdr.scan.state, memory_order_relaxed) != SDR_SCAN_RUNNING)
                return; /* disabled or reset */
        } while (now_us() - begin < length);
    }
    sdr.scan.dbm = zb_energy_dbm(&best, &sdr_cal);
    rx_stop();
    (void)tune(g.home);
    if (g.cfg.rx_on)
        rx_start();
    atomic_store_explicit(&sdr.scan.state, SDR_SCAN_READY, memory_order_release);
    wake(sdr.host_task);
}

/* ---- task ------------------------------------------------------------------------------------- */

void sdr_radio_task(void *arg)
{
    const TaskHandle_t starter = arg;
    zb_demod_init(&g.demod, on_event, NULL);
    zb_mod_wave_init(&sdr.wave, ZB_MOD_AMPLITUDE_DEFAULT, false, &lut);
    defaults();
    g.rnd = esp_random() | 1u;
#ifdef CONFIG_SDR_RADIO_LINK_EXP
    xp.rnd = esp_random() | 1u;
    xp.arm = xp_draw(XP_ARMS);
    zb_spsc_init(&sdr_exp.ring, XP_SLOTS);
#endif
    zb_mac_tx_init(&sdr.tx, sdr.tx.cca_threshold_dbm, rng, NULL);
    sdr.tx.retry_gap_us = CONFIG_SDR_RADIO_RETRY_GAP_US;
    /* Only this task uses the driver. With its recursive lock held for good, the lock calls inside the
     * turnaround only count, and stay out of the scheduler. */
    sdr_mutex_lock(&esp_sdr_lock);
    int err = esp_sdr_init();
#ifdef CONFIG_SDR_RADIO_ACK_SELFTEST
    fake_init();
#endif
    if (!err) {
        esp_sdr_turn_retune = false; /* same channel for receive and transmit: do not relock */
        esp_sdr_turn_settle_us = 25;
        err = esp_sdr_rx_set_gain(CONFIG_SDR_RADIO_RX_GAIN);
    }
    g.bank_dirty = true;
    want_ack(0, true);
    xTaskNotify(starter, err ? 2u : 1u, eSetValueWithOverwrite);
    if (err)
        vTaskDelete(NULL);

    for (;;) {
        command();
        if (!g.enabled) {
            idle_wait();
            continue;
        }
        const bool hold = command_waiting();
        if (!g.tx_active && !hold && !zb_demod_in_frame(&g.demod) &&
            atomic_load_explicit(&sdr.scan.state, memory_order_acquire) == SDR_SCAN_WANTED) {
            scan();
            continue;
        }
        if (!g.tx_active && !hold &&
            atomic_load_explicit(&sdr.scan.state, memory_order_acquire) != SDR_SCAN_WANTED)
            tx_begin();
        if (!g.tx_active && g.tuned != g.home && !zb_demod_in_frame(&g.demod) && !tune(g.home)) {
            irq_on(); /* synthesizer trouble: try again. No beat, so the watchdog ends it after 2 s */
            (void)ulTaskNotifyTake(pdTRUE, 1);
            continue;
        }
        if (g.cfg.rx_on || g.tx_active) {
            rx_start();
#ifdef CONFIG_SDR_RADIO_ACK_SELFTEST
            fake_next();
#endif
            rx_block(true);
            tx_drive();
        } else {
            rx_stop();
            idle_wait();
        }
    }
}
