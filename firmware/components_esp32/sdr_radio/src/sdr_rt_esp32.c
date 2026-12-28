/*
 * sdr_rt_esp32.c - the radio loop on core 1 of the original ESP32 (ESP32-D0WD-V3).
 * SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
 *
 * The loop, the MAC glue, the commands and the energy scan follow firmware/components/sdr_radio/src/sdr_rt.c,
 * the loop of the ESP32-S3, whose capture rotation and sentinels adapt daniloc/esp32s3-zigbee-sdr (MIT, notice
 * in firmware/components/README.md). What differs is the chip (docs/measurements/M15-esp32-bringup.md):
 *
 *   - Capture: one ring of 8192 samples in two 32 KiB halves at 0x3ffe8000. The engine writes into the half
 *     that MAC_DUMP_MODE names, at the ring position; the processor reads the other one.
 *   - Transmit: the playback engine of this chip does not reach its converter. The processor steps the
 *     vendor's tone generator once per 0.5 us chip instead (zb_msk.h). No sample memory, no renderer; core 1
 *     is busy for the length of the frame.
 *   - Front end: sequences rebuilt from the vendor's routines (docs/research/09-esp32-wroom-32e.md).
 *
 * Everything here is in IRAM/DRAM (linker.lf); the vendor routines it calls are partly in flash.
 */
#include <string.h>

#include "esp_cpu.h"
#include "esp_event.h"
#include "esp_private/esp_clk.h"
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "heap_memory_layout.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "soc/dport_access.h"
#include "soc/dport_reg.h"
#include "soc/rtc.h"
#include "soc/soc.h"
#include "xtensa/config/core.h"
#include "xtensa/xtruntime.h"

#include "sdr_priv.h"
#include "zb_demod.h"
#include "zb_msk.h"

_Static_assert(CONFIG_SDR_RADIO_RETRY_GAP_US <= ZB_RETRY_GAP_MAX_US, "retry gap");

/* Both halves of the capture area, kept out of the heap. The linker script checks .data and .bss. */
SOC_RESERVE_MEMORY_REGION(0x3ffe8000, 0x3fff8000, esp32_rf_dump)

/* ---- the chip ------------------------------------------------------------------------------- */

#define CTRL 0x60033d90u  /* capture: 31 run, 17 ring, 16 = 16 MS/s, 14:0 count */
#define INDEX (CTRL + 4u) /* write position, words */
#define LANES 0x60033dc4u
#define LANES_IQ 0x03020100u
#define RX_GAIN 0x3ff5c02cu /* 31:24 index, 23 force */
#define FE_GAIN 0x3ff46000u /* 1 = force index, 17:10 forced index, 25:18 base of the Wi-Fi gain entries */
#define FE_CTRL 0x3ff460a0u /* 9:8 receive, 11:10 transmit, 17:16 transmit clock; 2 = forced off, 3 = forced on */
#define ADC_ON_FORCE (BIT(9) | BIT(8))
#define TONE 0x3ff460b8u /* 29 fine steps, 18 enable, 17:10 minus the attenuation in quarter dB, 8:0 frequency */
#define TONE_FINE 0x3ff450a8u /* 1:0 two more frequency bits below those */
#define OWNER DPORT_IRAM_DRAM_AHB_SEL_REG
#define OWNER_M ((uint32_t)DPORT_MAC_DUMP_MODE_M)
#define OWNER_S DPORT_MAC_DUMP_MODE_S

extern void rom_pbus_workmode(void);
extern void rom_pbus_xpd_rx_on(int);
extern void rom_pbus_xpd_tx_off(void);
extern void rom_set_rxclk_en(int);
extern void rom_stop_tx_tone(int which);
extern void ram_pbus_xpd_tx_on(uint16_t pa, uint16_t bb);
extern void ram_set_txclk_en(uint8_t en);
extern void set_tx_gain_table(uint16_t pa, uint16_t bb);
extern uint8_t force_tx_gain_en;
extern void set_chanfreq(unsigned mhz, unsigned mode);
extern void rom_set_rf_freq_offset(unsigned crystal, unsigned mhz, int offset);
extern unsigned ram_chip_i2c_readReg(unsigned, unsigned, unsigned);
extern void ram_chip_i2c_writeReg(unsigned, unsigned, unsigned, unsigned);

#define RING 8192u
#define BLOCK ZB_RX_BLOCK
#define CYC_US 240u
#define CYC_SAMPLE 15u
#define FRAME_BLOCK 256u      /* block length from the PHR on: the end of the frame is seen sooner */
#define MARKS 48u             /* sentinels after the planned end of a block */
#define SENTINEL 0xa5a0055au  /* samples have 0, 2 or 0xb in bits 31:28 */
#define OVERRUN_SAMPLES 6000u /* further behind than this: the ring is about to lap us */
#define ACK_MAX_LATE_US 100
#define ACK_LATE_US 10
#define HIST 4u
#define ENERGY_STRIDE 15u
#define IDLE_ENERGY 16u
#define FRONT_END_US 70u    /* the switch to transmit takes up to 56 us, 25 of them settling */
#define CHIP_CYCLES 120u    /* 0.5 us */
#define TONE_STEPS 13u      /* 506 kHz: a quarter turn per chip needs 500 */
#define TONE_ATT_Q2 ((unsigned)CONFIG_SDR_RADIO_ESP32_TONE_ATT_Q2)
#define TX_PA ((uint16_t)CONFIG_SDR_RADIO_ESP32_TX_PA)
#define TX_BB ((uint16_t)CONFIG_SDR_RADIO_ESP32_TX_BB)
#define TX_DBM_ESTIMATE (-45) /* UNVERIFIED-HW: from the level a second board showed at half a metre */

/* dBm = 10 log10(LSB^2) + offset - slope * (gain index - 64). Slope from the noise sweep of M15, 0.87 dB per
 * index; the offset is the S3's estimate. */
/* UNVERIFIED-HW: absolute RSSI, and with it the CCA threshold and energy scan values. */
#define CAL_SLOPE_Q8 223
const zb_energy_cal_t sdr_cal = {.offset_q8 = CONFIG_SDR_RADIO_RSSI_OFFSET_DB * 256 + 64 * CAL_SLOPE_Q8,
                                 .slope_q8 = CAL_SLOPE_Q8, .table = NULL, .table_len = 0};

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
    uint32_t owner_saved, owner_base, adc_saved, lanes_saved;
    unsigned active;     /* half being written */
    uint32_t from;       /* first sample not processed; its low 13 bits are the ring index */
    uint32_t target;     /* planned end of the current block */
    uint32_t mark_at[2]; /* sample number at which half n has sentinels */
    bool marked[2];
    uint32_t s0, c0;     /* sample s0 was written at CPU cycle c0 ... */
    uint64_t us0;        /* ... and radio time us0 */
    uint32_t started;    /* cycles */
    unsigned unmeasured; /* blocks since the last energy measurement */
    uint32_t regain_us;
    unsigned gain_bad;

    /* energy of the newest blocks, [0] newest; and of the newest block inside a frame */
    zb_energy_t hist[HIST];
    unsigned nhist;
    zb_energy_t in_frame;

    /* frame being received */
    bool ended; /* END seen, not handled yet */
    uint32_t sfd_sample, end_sample;
    bool fcs_ok;
    uint8_t lqi, len;
    zb_mac_rx_t rx;
    uint8_t psdu[ZB_PSDU_MAX];

    /* the acknowledgement prepared ahead */
    bool ack_ready, ack_fp;
    uint8_t ack_seq;
    uint32_t ack_words[ZB_PPDU_SYMBOLS(ZB_ACK_LEN)];

    /* transmission in progress */
    bool tx_active;
    zb_mac_tx_action_t act;
    unsigned tx_symbols;
    uint32_t tx_words[ZB_MSK_SYMBOLS_MAX];
    rcp_tx_result_t report;
    uint32_t rnd;

    /* front end */
    uint32_t fe_ctrl_saved;
    uint8_t gain_en_saved;
} g;

/* ---- small helpers ------------------------------------------------------------------------ */

static inline uint32_t rd(uint32_t a) { return *(volatile uint32_t *)a; }
static inline void wr(uint32_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline uint32_t cycles(void) { return esp_cpu_get_cycle_count(); }
static inline uint32_t now_us(void) { return (uint32_t)esp_timer_get_time(); }
static inline uint32_t cycle_of(uint32_t s) { return g.c0 + (s - g.s0) * CYC_SAMPLE; }
static inline uint64_t us_of(uint32_t s) { return g.us0 + (uint64_t)(int64_t)((int32_t)(s - g.s0) / 16); }
static inline void beat(void) { atomic_fetch_add_explicit(&sdr.heartbeat, 1u, memory_order_relaxed); }
static inline uint32_t *half_of(unsigned h) { return (uint32_t *)0x3ffe8000u + h * RING; }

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

/* One level per build: the gain pair and tone level of the configuration, by default the lowest. */
int sdr_tx_step_dbm(int step)
{
    (void)step;
    return TX_DBM_ESTIMATE;
}

int sdr_tx_step(int dbm)
{
    (void)dbm;
    return 0;
}

/* The S3 driver renders waveforms on core 0. Nothing to render here; sdr_ops.c still starts the task. */
void sdr_render_task(void *arg)
{
    (void)arg;
    vTaskDelete(NULL);
}

/* ---- front end ------------------------------------------------------------------------------ */

/* The engine drops a forced index that equals the one it has: write a neighbour first. */
static void gain_force(void)
{
    const unsigned gain = CONFIG_SDR_RADIO_RX_GAIN, other = gain ? gain - 1u : 1u;
    const uint32_t held = (rd(RX_GAIN) & 0x00ffffffu) | BIT(23);
    wr(RX_GAIN, held | (other << 24));
    esp_rom_delay_us(2);
    wr(RX_GAIN, held | (gain << 24));
    esp_rom_delay_us(2);
}

/* Receive to transmit in work mode, at the gain pair of the build (the lowest unless configured). After the debug-mode sequence of the vendor's test
 * code the converter stays idle until a retune; after this one the receiver comes back (M15). */
static void tx_on(void)
{
    g.fe_ctrl_saved = rd(FE_CTRL);
    rom_stop_tx_tone(0);
    g.gain_en_saved = force_tx_gain_en;
    force_tx_gain_en = 1;
    set_tx_gain_table(TX_PA, TX_BB);
    const uint32_t fg = rd(FE_GAIN);
    wr(FE_GAIN, (fg & ~(0xffu << 10)) | (((fg >> 18) & 0xffu) << 10));
    wr(FE_GAIN, rd(FE_GAIN) | 2u);
    ram_pbus_xpd_tx_on(TX_PA, TX_BB);
    ram_set_txclk_en(1);
    wr(FE_CTRL, (rd(FE_CTRL) & ~0xf00u) | 0xe00u);
    esp_rom_delay_us(25);
}

static void tx_off(void)
{
    wr(FE_CTRL, (rd(FE_CTRL) & ~0xc00u) | 0x800u);
    esp_rom_delay_us(1);
    rom_pbus_xpd_tx_off();
    rom_stop_tx_tone(0);
    ram_set_txclk_en(0);
    wr(FE_GAIN, rd(FE_GAIN) & ~2u);
    wr(FE_CTRL, (rd(FE_CTRL) & ~0x33f00u) | (g.fe_ctrl_saved & 0x33f00u));
    force_tx_gain_en = g.gain_en_saved;
    rom_pbus_workmode();
    rom_pbus_xpd_tx_off();
    rom_pbus_xpd_rx_on(1);
    rom_set_rxclk_en(1);
    gain_force();
}

/* May this build transmit on the tuned channel? The radio path has had no compliance testing. */
static inline bool tx_allowed(void)
{
    return CONFIG_SDR_RADIO_ESP32_TX_CHANNEL == 255 || g.tuned == CONFIG_SDR_RADIO_ESP32_TX_CHANNEL;
}

/*
 * The frame: one frequency step per chip. The chain is on; the first chip starts at once. The frequency
 * word is split over two registers; between the two writes the tone is 78 kHz off for about 50 ns.
 * Returns the number of chips whose writes came late.
 */
static uint32_t emit(const uint32_t *words, unsigned symbols)
{
    const uint32_t base = (rd(TONE) & 0xf0000000u) | BIT(29) | (((0u - TONE_ATT_Q2) & 0xffu) << 10);
    const uint32_t fine0 = rd(TONE_FINE) & ~3u;
    const uint32_t up = TONE_STEPS, down = 0u - up;
    const uint32_t tone[2] = {base | BIT(18) | ((down >> 2) & 0x1ffu), base | BIT(18) | ((up >> 2) & 0x1ffu)};
    const uint32_t fine[2] = {fine0 | (down & 3u), fine0 | (up & 3u)};
    uint32_t late = 0, t = cycles();
    for (unsigned s = 0; s < symbols; s++) {
        const uint32_t w = words[s];
        for (unsigned k = 32; k-- > 0;) {
            const unsigned d = (w >> k) & 1u;
            wr(TONE_FINE, fine[d]);
            wr(TONE, tone[d]);
            t += CHIP_CYCLES;
            late += (int32_t)(cycles() - t) > 0;
            while ((int32_t)(cycles() - t) < 0) {
            }
        }
    }
    wr(TONE, base);
    wr(TONE_FINE, fine0);
    return late;
}

/* ---- capture -------------------------------------------------------------------------------- */

static inline void select_half(unsigned h)
{
    _DPORT_REG_WRITE(OWNER, g.owner_base | ((h ? 1u : 2u) << OWNER_S));
}

static void rx_stop(void)
{
    if (!g.capturing)
        return;
    wr(CTRL, 0);
    esp_rom_delay_us(10);
    _DPORT_REG_WRITE(OWNER, g.owner_saved);
    wr(LANES, g.lanes_saved);
    wr(FE_CTRL, (rd(FE_CTRL) & ~ADC_ON_FORCE) | g.adc_saved);
    g.capturing = false;
    atomic_store_explicit(&sdr.rssi.valid, 0u, memory_order_release);
    zb_demod_reset(&g.demod); /* may call on_event with ABORT */
}

/* Half h (owned by the processor) will next be switched off around sample `end`, which is on the block grid,
 * so the marks never cross the end of the ring. */
static void mark(unsigned h, uint32_t end)
{
    uint32_t *w = half_of(h) + (end & (RING - 1u));
    for (unsigned k = 0; k < MARKS; k++)
        w[k] = SENTINEL;
    g.mark_at[h] = end;
    g.marked[h] = true;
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
    irq_off();
    wr(CTRL, 0);
    g.adc_saved = rd(FE_CTRL) & ADC_ON_FORCE;
    wr(FE_CTRL, rd(FE_CTRL) | ADC_ON_FORCE); /* without it the converter is gated and repeats one word */
    esp_rom_delay_us(2);
    g.owner_saved = _DPORT_REG_READ(OWNER);
    g.owner_base = g.owner_saved & ~OWNER_M;
    g.lanes_saved = rd(LANES);
    wr(LANES, LANES_IQ);
    g.active = 0;
    select_half(0);
    const uint32_t ctrl = BIT(17) | BIT(16) | RING;
    wr(CTRL, ctrl);
    wr(CTRL, ctrl | BIT(31));
    g.c0 = cycles();
    const uint32_t at = rd(INDEX) & (RING - 1u);
    g.us0 = (uint64_t)esp_timer_get_time();
    g.s0 = ((g.from + 2u * RING) & ~(RING - 1u)) | at;
    g.from = g.s0 + 4u; /* the word at the index may not have been written yet */
    g.target = grid_after(g.from, BLOCK);
    g.marked[0] = false;
    mark(1, g.target + BLOCK);
    g.nhist = 0;
    g.gain_bad = 0;
    g.started = g.c0;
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

/* Prepare the acknowledgement while its frame is still arriving: 22 table look-ups. */
static void want_ack(uint8_t seq, bool fp)
{
    if (g.ack_ready && g.ack_seq == seq && g.ack_fp == fp)
        return;
    uint8_t ack[ZB_ACK_LEN];
    zb_mac_build_ack(ack, seq, fp);
    (void)zb_msk_frame(g.ack_words, ack, ZB_ACK_LEN);
    g.ack_seq = seq;
    g.ack_fp = fp;
    g.ack_ready = true;
}

/*
 * Send the ACK for the frame that ended at sample `end`. Leaves the capture stopped.
 * The slack is what is left when the front end is ready; a second board with the S3 firmware accepted
 * 1,185 of 1,200 such ACKs from the bring-up firmware (M15).
 */
static bool send_ack(uint8_t seq, bool fp, uint32_t end)
{
    const uint32_t due = cycle_of(end) + ZB_TURNAROUND_US * CYC_US - CONFIG_SDR_RADIO_ACK_TRIM_CYCLES;
    want_ack(seq, fp); /* normally a no-op */
    rx_stop();
    if (!tx_allowed()) {
        sdr.stats.ack_suppressed++;
        sdr.diag.ack_fault++;
        return false;
    }
    irq_off();
    while ((int32_t)(due - FRONT_END_US * CYC_US - cycles()) > 0) {
    }
    const uint32_t t = cycles();
    tx_on();
    const uint32_t cost = cycles() - t;
    if (cost > sdr.diag.front_end_max)
        sdr.diag.front_end_max = cost;
    const int32_t slack = (int32_t)(due - cycles());
    const bool intime = slack >= -ACK_MAX_LATE_US * (int32_t)CYC_US;
    slack_count(slack / (int32_t)CYC_US);
    if (intime) {
        while ((int32_t)(due - cycles()) > 0) {
        }
        sdr.diag.tx_render_late += emit(g.ack_words, ZB_PPDU_SYMBOLS(ZB_ACK_LEN));
    }
    tx_off();
    if (intime) {
        sdr.stats.ack_sent++;
        if (slack < -ACK_LATE_US * (int32_t)CYC_US)
            sdr.stats.ack_late++;
    } else {
        sdr.stats.ack_suppressed++;
    }
    return intime;
}

/* Send the frame in g.tx_words and restart the capture. *end_us: air time of the end of the frame. */
static bool send_frame(const rcp_tx_request_t *q, bool timed, uint32_t *end_us)
{
    if (!tx_allowed()) {
        sdr.diag.tx_dac_fault++;
        *end_us = now_us();
        return false;
    }
    rx_stop();
    irq_off();
    uint32_t t = cycles();
    tx_on();
    const uint32_t cost = cycles() - t;
    if (cost > sdr.diag.front_end_max)
        sdr.diag.front_end_max = cost;
    if (timed) {
        const int32_t ahead = (int32_t)(q->sfd_at_us - ZB_SHR_US - now_us());
        const uint32_t due = cycles() + (uint32_t)(ahead > 0 ? ahead : 0) * CYC_US;
        while ((int32_t)(due - cycles()) > 0) {
        }
    }
    const uint64_t begin_us = (uint64_t)esp_timer_get_time();
    sdr.diag.tx_render_late += emit(g.tx_words, g.tx_symbols);
    t = cycles();
    tx_off();
    rx_start();
    t = cycles() - t;
    if (t > sdr.diag.rx_back_max)
        sdr.diag.rx_back_max = t;
    g.report.timestamp_us = begin_us + ZB_SHR_US;
    *end_us = (uint32_t)begin_us + g.tx_symbols * ZB_SYMBOL_US;
    sdr.stats.tx_attempts++;
    return true;
}

/* ---- receiving -------------------------------------------------------------------------------- */

static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    switch (ev->kind) {
    case ZB_DEMOD_EV_SFD:
        g.sfd_sample = ev->sample;
        sdr.diag.sfd++;
        zb_energy_reset(&g.in_frame);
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
    default: /* an event kind that does not exist */
        break;
    }
    return true;
}

static zb_mac_tx_event_t tx_event(zb_mac_tx_ev_kind_t kind, uint32_t t)
{
    return (zb_mac_tx_event_t){.kind = kind, .now_us = t, .carrier = zb_demod_in_frame(&g.demod)};
}

/* Power of the end of the frame: the newest block measured inside it and the frame's part of the current
 * run. The block before is in the half that the engine owns now, which the processor cannot read. */
static int8_t frame_rssi(const uint32_t *run, uint32_t run_first)
{
    zb_energy_t e = g.in_frame;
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
    const zb_mac_verdict_t v = *zb_mac_rx_end(&g.rx, g.fcs_ok);
    if (!g.fcs_ok) {
        sdr.stats.rx_bad_fcs++;
        return false;
    }
    sdr.stats.rx_good++;
    const uint8_t seq = g.rx.hdr.seq;
    const uint64_t sfd_us = us_of(g.sfd_sample);
    bool deliver = v.accept == ZB_DECISION_YES, ack = v.ack == ZB_DECISION_YES, acked = false;
    uint32_t slot = 0;
    if (!deliver && !v.is_ack)
        sdr.stats.rx_filtered++;
    if ((deliver || ack) && !zb_spsc_can_push(&sdr.rx_ring, &slot)) {
        sdr.stats.rx_dropped++; /* no ACK either: the sender will repeat it */
        deliver = ack = false;
    }
    /* Before the ACK: afterwards the capture is stopped, but these words stay where they are. */
    const int8_t rssi = deliver || v.is_ack ? frame_rssi(run, run_first) : ZB_DBM_INVALID;
    if (ack)
        acked = send_ack(seq, v.fp, g.end_sample);
    if (!deliver && !v.is_ack)
        return ack;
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
        }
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
 * Wait for the next block, switch halves, process. As rx_block of the S3 loop: the block is planned to end
 * on the 1024-sample grid, or just after the end of the frame being received; sentinels placed one visit
 * ahead show where the engine really left the half.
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
        const uint32_t have = (rd(INDEX) - g.from) & (RING - 1u);
        if (have >= want && have < RING - 64u)
            break;
        if (cycles() - entered > want * CYC_SAMPLE + 300u * CYC_US) {
            sdr.diag.capture_stalls++;
            restart();
            return;
        }
    }

    beat(); /* not before: a capture engine that stays dead must end in a watchdog restart */

    const unsigned h = g.active, next = 1u - h;
    select_half(next);
    const uint32_t switched = cycles();
    const uint32_t late = ((rd(INDEX) - g.from) & (RING - 1u)) - want;
    uint32_t *const words = half_of(h);
    uint32_t extra = late > 3u ? late - 3u : 0u, gap = late + 2u - extra;
    if (g.marked[h] && g.mark_at[h] == target && late < MARKS) {
        const uint32_t *tail = words + (target & (RING - 1u));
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
    if (want > BLOCK * 3u / 4u) {
        if (late > sdr.diag.lag_max)
            sdr.diag.lag_max = late;
        if (late > MARKS)
            sdr.diag.late_blocks++;
    }

    const uint32_t count = want + extra, first = g.from;
    g.active = next;
    g.from = first + count + gap;
    const uint32_t step = demodulate && zb_demod_frame_end(&g.demod, &end) ? FRAME_BLOCK : BLOCK;
    g.target = grid_after(g.from, step);
    if (((g.target + step - first) & (RING - 1u)) >= count) /* not over samples still to be read */
        mark(h, g.target + step);
    else
        g.marked[h] = false;
    const uint32_t gain = zb_port_rx_gain(words[(first + count / 2u) & (RING - 1u)]) & 0x7fu;

    /* Energy is for CCA, scan and RSSI requests. Not inside a frame: every cycle counts for its ACK. */
    zb_energy_t e;
    zb_energy_t *sum = !demodulate || g.tx_active || ++g.unmeasured >= IDLE_ENERGY ? &e : NULL;
    if (sum && demodulate && zb_demod_in_frame(&g.demod))
        sum = NULL;
    if (sum)
        zb_energy_reset(sum);
    for (uint32_t k = 0; k < count;) {
        const uint32_t at = (first + k) & (RING - 1u);
        const uint32_t n = count - k < RING - at ? count - k : RING - at;
        const uint32_t *w = words + at;
        const uint32_t fed = cycles();
        const bool stopped = demodulate && feed(w, n, first + k);
        sdr.diag.feed_cycles16 += (cycles() - fed) / 16u;
        if (stopped) {
            rx_start(); /* the rest of the block is from before our ACK */
            return;
        }
        const uint32_t skip = k ? 0u : 8u;
        const bool inside = demodulate && zb_demod_in_frame(&g.demod);
        if (inside)
            sum = NULL;
        if (sum && n > 32u)
            zb_energy_add(sum, w + skip, n - skip - 4u, ENERGY_STRIDE);
        if (inside && n > 32u) { /* a dozen samples: the level for the frame's RSSI */
            zb_energy_reset(&g.in_frame);
            zb_energy_add(&g.in_frame, w + skip, n - skip - 4u, ENERGY_STRIDE);
        }
        k += n;
    }
    if (sum) {
        for (unsigned k = HIST - 1u; k; k--)
            g.hist[k] = g.hist[k - 1u];
        g.hist[0] = *sum;
        if (g.nhist < HIST)
            g.nhist++;
        publish_energy();
        g.unmeasured = 0;
    } else {
        g.nhist = 0; /* only consecutive blocks count */
    }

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

    /* The samples carry the gain index in use; a forced one can get lost. */
    g.gain_bad = gain == CONFIG_SDR_RADIO_RX_GAIN ? 0 : g.gain_bad + 1u;
    if (g.gain_bad > 2u && !g.tx_active && !zb_demod_in_frame(&g.demod) && now_us() - g.regain_us > 100000u) {
        g.regain_us = now_us();
        sdr.diag.gain_lost++;
        rx_stop();
        gain_force();
        rx_start();
    } else if (CONFIG_SDR_RADIO_RX_WINDOW_MS && !g.tx_active && !zb_demod_in_frame(&g.demod) &&
               cycles() - g.started > CONFIG_SDR_RADIO_RX_WINDOW_MS * 1000u * CYC_US) {
        restart();
    }
}

/* Synthesizer to a channel, receiver stopped. About 0.6 ms, interrupts enabled: the routines are in flash. */
static bool tune(uint8_t channel)
{
    if (g.tuned == channel)
        return true;
    rx_stop();
    irq_on();
    const uint32_t t = now_us();
    set_chanfreq(2412, 0);
    /* Release the fixed PLL capacitor, then set the frequency directly: off the Wi-Fi channel grid. */
    const unsigned cap = ram_chip_i2c_readReg(0x62, 1, 0);
    ram_chip_i2c_writeReg(0x62, 1, 0, cap & ~0x80u);
    const soc_xtal_freq_t xtal = rtc_clk_xtal_freq_get();
    rom_set_rf_freq_offset(xtal == SOC_XTAL_FREQ_26M ? 1u : xtal == SOC_XTAL_FREQ_24M ? 2u : 0u,
                           ZB_CHANNEL_MHZ(channel), 0);
    rom_pbus_workmode();
    rom_pbus_xpd_tx_off();
    rom_pbus_xpd_rx_on(1);
    rom_set_rxclk_en(1);
    gain_force();
    const uint32_t took = now_us() - t;
    if (took > sdr.diag.tune_us_max)
        sdr.diag.tune_us_max = took;
    g.tuned = channel;
    return true;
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
    g.tx_symbols = zb_msk_frame(g.tx_words, q->psdu, q->len);
    g.report = (rcp_tx_result_t){0};
    g.tx_active = true;
    g.act = zb_mac_tx_start(&sdr.tx, q, now_us());
}

/* Do what the state machine asks until it has to wait for time or samples. */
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
            if ((int32_t)(g.act.at_us - t) > 0)
                return;
            g.act = zb_mac_tx_event(&sdr.tx, &e);
            break;
        case ZB_TX_DO_CCA:
            e.kind = ZB_TX_EV_CCA;
            if (!carrier) {
                zb_energy_t sum;
                if (!recent_energy(&sum, ZB_RX_US(ZB_CCA_US)))
                    return;
                e.energy_dbm = zb_energy_dbm(&sum, &sdr_cal);
            }
            sdr.stats.cca_busy += carrier || (sdr.tx.cca_threshold_dbm != ZB_DBM_INVALID &&
                                              e.energy_dbm > sdr.tx.cca_threshold_dbm);
            g.act = zb_mac_tx_event(&sdr.tx, &e);
            break;
        case ZB_TX_DO_TRANSMIT:
            e.kind = ZB_TX_EV_TX_DONE;
            e.ok = send_frame(q, q->timed && g.act.attempts == 0, &e.now_us);
            e.carrier = false;
            g.act = zb_mac_tx_event(&sdr.tx, &e);
            break;
        case ZB_TX_DO_LISTEN_ACK:
            g.act = zb_mac_tx_event(&sdr.tx, &e);
            if (g.act.kind == ZB_TX_DO_LISTEN_ACK)
                return;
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
    default: /* a command that does not exist: answered like one that did nothing */
        break;
    }
    sdr.cmd.result = r;
    const uint32_t n = atomic_load_explicit(&sdr.cmd.posted, memory_order_relaxed);
    atomic_store_explicit(&sdr.cmd.done, n, memory_order_release);
    while (pause && atomic_load_explicit(&sdr.resume, memory_order_acquire) != n)
        idle_wait();
}

/* UNVERIFIED-HW: scan values. */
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

/* As the upstream capture project does: the Wi-Fi driver is started without a mode, so it brings the PHY up
 * and sends nothing. Flash code, called before core 1 masks its interrupts. */
static bool phy_up(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND)
        e = nvs_flash_erase() == ESP_OK ? nvs_flash_init() : ESP_FAIL;
    if (e != ESP_OK || esp_event_loop_create_default() != ESP_OK)
        return false;
    const wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    return esp_wifi_init(&cfg) == ESP_OK && esp_wifi_set_storage(WIFI_STORAGE_RAM) == ESP_OK &&
           esp_wifi_set_mode(WIFI_MODE_NULL) == ESP_OK && esp_wifi_start() == ESP_OK &&
           esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK && esp_wifi_set_promiscuous(true) == ESP_OK &&
           esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE) == ESP_OK;
}

void sdr_radio_task(void *arg)
{
    const TaskHandle_t starter = arg;
    zb_demod_init(&g.demod, on_event, NULL);
    defaults();
    g.rnd = esp_random() | 1u;
    zb_mac_tx_init(&sdr.tx, sdr.tx.cca_threshold_dbm, rng, NULL);
    sdr.tx.retry_gap_us = CONFIG_SDR_RADIO_RETRY_GAP_US;
    const bool ok = phy_up();
    want_ack(0, true);
    xTaskNotify(starter, ok ? 1u : 2u, eSetValueWithOverwrite);
    if (!ok)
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
            irq_on();
            (void)ulTaskNotifyTake(pdTRUE, 1);
            continue;
        }
        if (g.cfg.rx_on || g.tx_active) {
            rx_start();
            rx_block(true);
            tx_drive();
        } else {
            rx_stop();
            idle_wait();
        }
    }
}
