/*
 * Radio bring-up for the original ESP32 (ESP32-DevKitC-V4). Line commands on UART0, 115200 8N1.
 * SPDX-License-Identifier: AGPL-3.0-or-later AND GPL-3.0-or-later
 *
 * The capture register sequence, the tuning and the gain reload are adapted from ESPARGOS esp-sdr
 * (github.com/ESPARGOS/esp-sdr @ 18edfec, main/targets/esp32/receiver.c, main/common/rx_gain_force.h,
 * main/diagnostics/ring_probe.h), GPL-3.0-or-later.
 *
 * Receive commands never switch the transmit chain on. The tx* commands do transmit; they refuse to run
 * until "txallow N" names the channel the owner of the board agreed to. 0x60033d98 is a register that no
 * vendor code uses; see docs/research/09-esp32-wroom-32e.md.
 */
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_attr.h"
#include "esp_chip_info.h"
#include "esp_cpu.h"
#include "esp_event.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "heap_memory_layout.h"
#include "nvs_flash.h"
#include "soc/dport_access.h"
#include "soc/dport_reg.h"
#include "soc/rtc.h"
#include "soc/soc.h"
#include "xtensa/config/core.h"
#include "xtensa/xtruntime.h"

#include "zb_demod.h"
#include "zb_mod.h"

/* Both 32 KiB halves of the capture area, kept out of the heap. */
SOC_RESERVE_MEMORY_REGION(0x3ffe8000, 0x3fff8000, esp32_rf_dump)

#define DUMP_CTRL 0x60033d90u  /* 31 run, 19 trigger, 18 done, 17 ring, 16 = 16 MS/s, 15 = 40 MS/s, 14:0 count */
#define DUMP_INDEX 0x60033d94u /* write position */
#define DAC_GUESS 0x60033d98u  /* where a playback control would be if the S2/S3 layout held */
#define DUMP_LANES 0x60033dc4u
#define RX_GAIN 0x3ff5c02cu
#define ADC_CTRL 0x3ff460a0u
#define ADC_ON_FORCE (BIT(9) | BIT(8))
#define WORDS 16384u
#define HALF 8192u
#define SENTINEL 0xa55aa55au
#define CYC_US 240u

static inline uint32_t rd(uint32_t a) { return *(volatile uint32_t *)a; }
static inline void wr(uint32_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static volatile uint32_t *const mem = (volatile uint32_t *)0x3ffe8000;

extern void rom_pbus_workmode(void);
extern void rom_pbus_xpd_rx_on(int);
extern void rom_pbus_xpd_tx_off(void);
extern void rom_set_rxclk_en(int);
extern void set_chanfreq(unsigned mhz, unsigned mode);
extern void rom_set_rf_freq_offset(unsigned crystal, unsigned mhz, int offset);
extern unsigned ram_chip_i2c_readReg(unsigned, unsigned, unsigned);
extern void ram_chip_i2c_writeReg(unsigned, unsigned, unsigned, unsigned);
extern unsigned rom_chip_i2c_readReg(unsigned, unsigned, unsigned);
extern void rom_chip_i2c_writeReg(unsigned, unsigned, unsigned, unsigned);

static int channel = 15, gain = -1, lpf = -1;
static unsigned gain_max, rate_bits = BIT(16), rate_hz = 16000000;
static unsigned last_n;

static int mhz_of(int ch) { return 2405 + 5 * (ch - 11); }

/* ---- radio ------------------------------------------------------------------------------------ */

static void apply_gain(void)
{
    if (gain < 0) {
        wr(RX_GAIN, rd(RX_GAIN) & ~BIT(23));
        return;
    }
    unsigned other = gain ? (unsigned)gain - 1u : 1u;
    uint32_t held = (rd(RX_GAIN) & 0x00ffffffu) | BIT(23);
    wr(RX_GAIN, held | (other << 24));
    esp_rom_delay_us(2);
    wr(RX_GAIN, held | ((unsigned)gain << 24));
    esp_rom_delay_us(2);
}

/* Analog receive low-pass: BBTOP registers 1 and 2, seven bits, 127 narrowest (about 12 MHz). -1 keeps what
 * the PHY calibrated. */
static unsigned lpf_cal[2];
static bool lpf_known;
static void apply_lpf(void)
{
    for (unsigned j = 0; j < 2; j++) {
        if (!lpf_known)
            lpf_cal[j] = rom_chip_i2c_readReg(0x67, 1, 1 + j);
        rom_chip_i2c_writeReg(0x67, 1, 1 + j, lpf < 0 ? lpf_cal[j] : ((lpf_cal[j] & ~127u) | (unsigned)lpf));
    }
    lpf_known = true;
    esp_rom_delay_us(10);
}

static void tune(int ch)
{
    unsigned mhz = (unsigned)mhz_of(ch);
    int64_t t = esp_timer_get_time();
    set_chanfreq(2412, 0);
    unsigned cap = ram_chip_i2c_readReg(0x62, 1, 0);
    ram_chip_i2c_writeReg(0x62, 1, 0, cap & ~0x80u);
    unsigned xtal = rtc_clk_xtal_freq_get();
    rom_set_rf_freq_offset(xtal == 26 ? 1 : xtal == 24 ? 2 : 0, mhz, 0);
    rom_pbus_workmode();
    rom_pbus_xpd_tx_off();
    rom_pbus_xpd_rx_on(1);
    rom_set_rxclk_en(1);
    apply_gain();
    apply_lpf();
    channel = ch;
    last_n = 0;
    (void)t;
}

/* ---- capture engine --------------------------------------------------------------------------- */

static struct {
    uint32_t owner, lanes, adc;
} saved;

static void engine_begin(unsigned mode)
{
    wr(DUMP_CTRL, 0);
    saved.adc = rd(ADC_CTRL) & ADC_ON_FORCE;
    wr(ADC_CTRL, rd(ADC_CTRL) | ADC_ON_FORCE);
    esp_rom_delay_us(2);
    saved.owner = DPORT_REG_READ(DPORT_IRAM_DRAM_AHB_SEL_REG);
    saved.lanes = rd(DUMP_LANES);
    DPORT_REG_WRITE(DPORT_IRAM_DRAM_AHB_SEL_REG,
                    (saved.owner & ~(uint32_t)DPORT_MAC_DUMP_MODE_M) | (mode << DPORT_MAC_DUMP_MODE_S));
    wr(DUMP_LANES, 0x03020100);
}

static void engine_end(void)
{
    wr(DUMP_CTRL, 0);
    esp_rom_delay_us(10);
    DPORT_REG_WRITE(DPORT_IRAM_DRAM_AHB_SEL_REG, saved.owner);
    wr(DUMP_LANES, saved.lanes);
    wr(ADC_CTRL, (rd(ADC_CTRL) & ~ADC_ON_FORCE) | saved.adc);
}

static void fill(uint32_t v)
{
    for (unsigned j = 0; j < WORDS; j++)
        mem[j] = v;
}

/* Words that no longer hold the sentinel, per half, with the first and the last position. */
static void spans(const char *tag)
{
    for (unsigned h = 0; h < 2; h++) {
        unsigned n = 0, first = 0, last = 0;
        for (unsigned j = 0; j < HALF; j++)
            if (mem[h * HALF + j] != SENTINEL) {
                if (!n++)
                    first = j;
                last = j;
            }
        printf("%s half%u@%p written=%u first=%u last=%u\n", tag, h, (void *)(uintptr_t)&mem[h * HALF], n, first, last);
    }
}

/* One snapshot of n samples. Returns false on a timeout. */
static bool snapshot(unsigned n, unsigned mode, unsigned *us, uint32_t *ctrl_out, uint32_t *index_out)
{
    engine_begin(mode);
    uint32_t ctrl = n | rate_bits;
    wr(DUMP_CTRL, ctrl | BIT(31));
    int64_t start = esp_timer_get_time();
    wr(DUMP_CTRL, rd(DUMP_CTRL) | BIT(19));
    wr(DUMP_CTRL, rd(DUMP_CTRL) & ~BIT(19));
    while (!(rd(DUMP_CTRL) & BIT(18)) && esp_timer_get_time() - start < 20000) {
    }
    uint32_t result = rd(DUMP_CTRL), index = rd(DUMP_INDEX);
    *us = (unsigned)(esp_timer_get_time() - start);
    engine_end();
    if (ctrl_out)
        *ctrl_out = result;
    if (index_out)
        *index_out = index;
    last_n = (result & BIT(18)) ? n : 0;
    return (result & BIT(18)) != 0;
}

static inline int rx_i(uint32_t w) { return (int32_t)(w << 12) >> 22; }
static inline int rx_q(uint32_t w) { return (int32_t)(w << 22) >> 22; }

typedef struct {
    float i, q, wide, narrow;
    int peak, clip, gmin, gmax, high;
} stats_t;

static void measure(unsigned n, stats_t *o)
{
    int64_t si = 0, sq = 0, sw = 0;
    double sn = 0;
    int ai = 0, aq = 0;
    memset(o, 0, sizeof *o);
    o->gmin = 255;
    for (unsigned k = 0; k < n; k++) {
        uint32_t w = mem[k];
        int i = rx_i(w), q = rx_q(w), g = (int)((w >> 20) & 255u);
        int m = abs(i) > abs(q) ? abs(i) : abs(q);
        si += i, sq += q, sw += i * i + q * q;
        if (m > o->peak)
            o->peak = m;
        if (m >= 511)
            o->clip++;
        if (g < o->gmin)
            o->gmin = g;
        if (g > o->gmax)
            o->gmax = g;
        if (w >> 28)
            o->high++;
        ai += i, aq += q;
        if ((k & 7u) == 7u) {
            sn += (double)ai * ai + (double)aq * aq;
            ai = aq = 0;
        }
    }
    o->i = (float)si / (float)n;
    o->q = (float)sq / (float)n;
    float dc = o->i * o->i + o->q * o->q;
    o->wide = (float)sw / (float)n - dc;
    o->narrow = (float)(sn / (n / 8u) / 64.0) - dc;
}

static float db(float p) { return 10.0f * log10f(p > 1e-3f ? p : 1e-3f); }

static void cmd_cap(unsigned n, unsigned mode)
{
    unsigned us;
    uint32_t ctrl, index;
    fill(SENTINEL);
    bool ok = snapshot(n, mode, &us, &ctrl, &index);
    printf("cap n=%u mode=%u ok=%d time=%uus ctrl=%08" PRIx32 " index=%08" PRIx32 "\n", n, mode, ok, us, ctrl, index);
    spans("cap");
    if (!ok)
        return;
    stats_t s;
    measure(n, &s);
    printf("stat ch=%d gain=%d dc=%.1f,%.1f wide=%.1fdB narrow=%.1fdB peak=%d clip=%d gainfield=%d..%d high4=%d\n",
           channel, gain, (double)s.i, (double)s.q, (double)db(s.wide), (double)db(s.narrow), s.peak,
           s.clip, s.gmin, s.gmax, s.high);
    printf("words %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 "\n", mem[0], mem[1], mem[2], mem[3]);
}

static void cmd_scan(unsigned bursts)
{
    int back = channel;
    printf("scan bursts=%u gain=%d rate=%u (dB re 1 LSB^2, DC removed per burst set)\n", bursts, gain, rate_hz);
    for (int ch = 11; ch <= 26; ch++) {
        tune(ch);
        float wide = 0, narrow = 0, maxn = -1e9f;
        float di = 0, dq = 0;
        int peak = 0, clip = 0, gmin = 255, gmax = 0;
        unsigned good = 0;
        for (unsigned b = 0; b < bursts; b++) {
            unsigned us;
            if (!snapshot(16380, 3, &us, NULL, NULL))
                continue;
            stats_t s;
            measure(16380, &s);
            wide += s.wide, narrow += s.narrow, di += s.i, dq += s.q;
            if (s.narrow > maxn)
                maxn = s.narrow;
            if (s.peak > peak)
                peak = s.peak;
            clip += s.clip;
            if (s.gmin < gmin)
                gmin = s.gmin;
            if (s.gmax > gmax)
                gmax = s.gmax;
            good++;
            vTaskDelay(pdMS_TO_TICKS(7));
        }
        if (!good) {
            printf("E ch=%d capture failed\n", ch);
            continue;
        }
        printf("E ch=%d mhz=%d dc=%.1f,%.1f wide=%.1fdB narrow=%.1fdB maxburst=%.1fdB peak=%d clip=%d gain=%d..%d n=%u\n",
               ch, mhz_of(ch), (double)(di / (float)good), (double)(dq / (float)good), (double)db(wide / (float)good),
               (double)db(narrow / (float)good), (double)db(maxn), peak, clip, gmin, gmax, good);
    }
    tune(back);
}

/* ---- probe B: does the engine run as a ring, and can live memory be read? ------------------- */

static void cmd_ring(unsigned us, unsigned mode, unsigned count, bool pulse)
{
    uint32_t live[16], after[16];
    fill(SENTINEL);
    uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    engine_begin(mode);
    uint32_t ctrl = BIT(17) | rate_bits | count;
    wr(DUMP_CTRL, ctrl);
    uint32_t c0 = esp_cpu_get_cycle_count();
    wr(DUMP_CTRL, ctrl | BIT(31));
    if (pulse) {
        wr(DUMP_CTRL, ctrl | BIT(31) | BIT(19));
        wr(DUMP_CTRL, ctrl | BIT(31));
    }
    uint32_t first = rd(DUMP_INDEX), prev = first & 0x7fffu, maxidx = 0, wraps = 0, changes = 0, done = 0, reads = 0;
    uint32_t c1;
    while ((c1 = esp_cpu_get_cycle_count()) - c0 < us * CYC_US) {
        uint32_t cur = rd(DUMP_INDEX) & 0x7fffu;
        if (cur != prev)
            changes++;
        if (cur < prev)
            wraps++;
        if (cur > maxidx)
            maxidx = cur;
        prev = cur;
        if (rd(DUMP_CTRL) & BIT(18))
            done++;
        reads++;
    }
    /* Live read: 16 words that the engine wrote a moment ago, while it still owns the memory. */
    uint32_t at = ((rd(DUMP_INDEX) & 0x3fffu) + WORDS - 64u) & (WORDS - 1u);
    for (unsigned j = 0; j < 16; j++)
        live[j] = mem[(at + j) & (WORDS - 1u)];
    uint32_t last = rd(DUMP_INDEX), ctrl_end = rd(DUMP_CTRL);
    c1 = esp_cpu_get_cycle_count();
    wr(DUMP_CTRL, 0);
    uint32_t stopped = rd(DUMP_INDEX);
    engine_end();
    XTOS_RESTORE_INTLEVEL(irq);
    for (unsigned j = 0; j < 16; j++)
        after[j] = mem[(at + j) & (WORDS - 1u)];
    unsigned same = 0, live_sent = 0;
    for (unsigned j = 0; j < 16; j++) {
        same += live[j] == after[j];
        live_sent += live[j] == SENTINEL;
    }
    printf("ring mode=%u count=%u pulse=%d rate=%u: %uus first=%08" PRIx32 " last=%08" PRIx32 " stopped=%08" PRIx32
           " ctrl=%08" PRIx32 " wraps=%" PRIu32 " changes=%" PRIu32 " max=%" PRIu32 " done_seen=%" PRIu32 " reads=%" PRIu32
           " cycles=%" PRIu32 "\n",
           mode, count, pulse, rate_hz, us, first, last, stopped, ctrl_end, wraps, changes, maxidx, done, reads, c1 - c0);
    printf("ring live read at %" PRIu32 ": same_as_after=%u/16 sentinel_live=%u/16 live %08" PRIx32 " %08" PRIx32
           " after %08" PRIx32 " %08" PRIx32 "\n",
           at, same, live_sent, live[0], live[1], after[0], after[1]);
    spans("ring");
}

/* Ring in mode a, switched to mode b after us1, stopped after us2 more. */
static void cmd_rot(unsigned a, unsigned b, unsigned us1, unsigned us2, unsigned count)
{
    fill(SENTINEL);
    uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    engine_begin(a);
    uint32_t ctrl = BIT(17) | rate_bits | count;
    wr(DUMP_CTRL, ctrl);
    wr(DUMP_CTRL, ctrl | BIT(31));
    uint32_t c0 = esp_cpu_get_cycle_count();
    while (esp_cpu_get_cycle_count() - c0 < us1 * CYC_US) {
    }
    uint32_t i0 = rd(DUMP_INDEX);
    uint32_t sel = DPORT_REG_READ(DPORT_IRAM_DRAM_AHB_SEL_REG);
    DPORT_REG_WRITE(DPORT_IRAM_DRAM_AHB_SEL_REG,
                    (sel & ~(uint32_t)DPORT_MAC_DUMP_MODE_M) | (b << DPORT_MAC_DUMP_MODE_S));
    uint32_t i1 = rd(DUMP_INDEX);
    uint32_t c1 = esp_cpu_get_cycle_count();
    while (esp_cpu_get_cycle_count() - c1 < us2 * CYC_US) {
    }
    uint32_t i2 = rd(DUMP_INDEX);
    wr(DUMP_CTRL, 0);
    engine_end();
    XTOS_RESTORE_INTLEVEL(irq);
    printf("rot %u->%u count=%u: index before switch=%08" PRIx32 " after=%08" PRIx32 " at stop=%08" PRIx32 "\n", a, b,
           count, i0, i1, i2);
    spans("rot");
}

static void cmd_modes(void)
{
    for (unsigned m = 0; m <= 3; m++) {
        unsigned us;
        uint32_t ctrl, index;
        fill(SENTINEL);
        bool ok = snapshot(16380, m, &us, &ctrl, &index);
        printf("modes mode=%u ok=%d time=%uus ctrl=%08" PRIx32 " index=%08" PRIx32 "\n", m, ok, us, ctrl, index);
        spans("modes");
    }
}

/* ---- probe C1: is there anything at the extrapolated playback registers? ---------------------- */

static void cmd_dacrb(void)
{
    for (uint32_t a = 0x60033d98u; a <= 0x60033da8u; a += 4) {
        uint32_t orig = rd(a);
        wr(a, 0x002abfffu);
        uint32_t x = rd(a);
        wr(a, 0x00154000u);
        uint32_t y = rd(a);
        wr(a, 0);
        uint32_t z = rd(a);
        wr(a, orig);
        printf("dacrb %08" PRIx32 ": orig=%08" PRIx32 " wrote 002abfff read %08" PRIx32 ", wrote 00154000 read %08" PRIx32
               ", wrote 0 read %08" PRIx32 "\n",
               a, orig, x, y, z);
    }
}

/* Start the supposed playback engine with the transmit chain off and time its "done" bit. */
static void cmd_dacrun(unsigned mode, uint32_t value, uint32_t pattern)
{
    fill(pattern);
    uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    engine_begin(mode);
    wr(DAC_GUESS, value & ~BIT(31));
    uint32_t c0 = esp_cpu_get_cycle_count(), c1 = c0, idx0 = rd(DAC_GUESS + 4);
    wr(DAC_GUESS, value | BIT(31));
    bool done = false;
    uint32_t idx_mid = 0;
    while ((c1 = esp_cpu_get_cycle_count()) - c0 < 10000u * CYC_US) {
        if (rd(DAC_GUESS) & BIT(18)) {
            done = true;
            break;
        }
        if (c1 - c0 < 100u * CYC_US)
            idx_mid = rd(DAC_GUESS + 4);
    }
    uint32_t end = rd(DAC_GUESS), idx1 = rd(DAC_GUESS + 4), cap = rd(DUMP_CTRL), capidx = rd(DUMP_INDEX);
    wr(DAC_GUESS, 0);
    engine_end();
    XTOS_RESTORE_INTLEVEL(irq);
    unsigned changed = 0;
    for (unsigned j = 0; j < WORDS; j++)
        changed += mem[j] != pattern;
    printf("dacrun mode=%u value=%08" PRIx32 ": done=%d after %" PRIu32 " cycles (%.1f us) reg=%08" PRIx32 " +4: %08" PRIx32
           " -> %08" PRIx32 " -> %08" PRIx32 " capture ctrl=%08" PRIx32 " index=%08" PRIx32 " memory words changed=%u\n",
           mode, value, done, c1 - c0, (double)(c1 - c0) / CYC_US, end, idx0, idx_mid, idx1, cap, capidx, changed);
}

/* ---- demodulator ------------------------------------------------------------------------------ */

static DRAM_ATTR zb_demod_t demod;
static struct {
    unsigned len;
    bool ok;
    unsigned err;
    uint32_t end;
    uint8_t psdu[ZB_PSDU_MAX];
} frames[8];
static unsigned nframes, frames_seen, frames_ok;
static bool print_frames;

static IRAM_ATTR bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    if (ev->kind != ZB_DEMOD_EV_END)
        return true;
    frames_seen++;
    frames_ok += ev->fcs_ok;
    if (nframes < 8) {
        frames[nframes].len = ev->len;
        frames[nframes].ok = ev->fcs_ok;
        frames[nframes].err = ev->chip_err_x16;
        frames[nframes].end = ev->sample;
        memcpy(frames[nframes].psdu, ev->psdu, ev->len);
        nframes++;
    }
    return true;
}

static void flush_frames(void)
{
    for (unsigned f = 0; f < nframes; f++) {
        printf("F len=%u fcs=%d chiperr16=%u end=%" PRIu32, frames[f].len, frames[f].ok, frames[f].err, frames[f].end);
        if (print_frames) {
            printf(" psdu=");
            for (unsigned k = 0; k < frames[f].len; k++)
                printf("%02x", frames[f].psdu[k]);
        } else {
            printf(" fcf=%02x%02x seq=%02x", frames[f].psdu[1], frames[f].psdu[0], frames[f].psdu[2]);
        }
        printf("\n");
    }
    nframes = 0;
}

/* Cost of zb_demod_feed on this core, interrupts masked, on freshly captured samples. */
static void cmd_cost(unsigned reps, unsigned block)
{
    uint64_t sum = 0;
    uint32_t max = 0, over = 0, blocks = 0;
    zb_demod_stats_t base = demod.stats;
    for (unsigned r = 0; r < reps; r++) {
        unsigned us;
        if (!snapshot(16380, 3, &us, NULL, NULL)) {
            printf("cost: capture failed\n");
            return;
        }
        zb_demod_reset(&demod);
        uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
        for (unsigned at = 0; at + block <= 16380; at += block) {
            uint32_t c = esp_cpu_get_cycle_count();
            (void)zb_demod_feed(&demod, (const uint32_t *)(uintptr_t)&mem[at], block, at);
            c = esp_cpu_get_cycle_count() - c;
            sum += c;
            blocks++;
            if (c > max)
                max = c;
            if (c > 15u * block)
                over++;
        }
        XTOS_RESTORE_INTLEVEL(irq);
        flush_frames();
        if ((r & 15u) == 15u)
            vTaskDelay(1);
    }
    printf("cost block=%u blocks=%" PRIu32 " avg=%.0f cycles max=%" PRIu32 " budget=%u over=%" PRIu32
           " per-1024=%.0f sync=%" PRIu32 " sfd=%" PRIu32 " good=%" PRIu32 " bad=%" PRIu32 "\n",
           block, blocks, (double)sum / blocks, max, 15u * block, over, (double)sum / blocks * 1024.0 / block,
           demod.stats.sync - base.sync, demod.stats.sfd - base.sfd, demod.stats.good - base.good,
           demod.stats.bad_fcs - base.bad_fcs);
}

/* Snapshot after snapshot through the demodulator. Each snapshot is 1.02 ms; the gaps are much longer. */
static void cmd_rx(unsigned ms)
{
    int64_t until = esp_timer_get_time() + (int64_t)ms * 1000;
    unsigned snaps = 0;
    zb_demod_stats_t base = demod.stats;
    frames_seen = frames_ok = 0;
    while (esp_timer_get_time() < until) {
        unsigned us;
        if (!snapshot(16380, 3, &us, NULL, NULL))
            break;
        zb_demod_reset(&demod);
        (void)zb_demod_feed(&demod, (const uint32_t *)(uintptr_t)mem, 16380, 0);
        snaps++;
        flush_frames();
        if ((snaps & 31u) == 31u)
            vTaskDelay(1);
    }
    printf("rx ch=%d %ums snapshots=%u on-air share=%.1f%% sync=%" PRIu32 " sfd=%" PRIu32 " good=%" PRIu32 " bad=%" PRIu32
           " aborted=%" PRIu32 "\n",
           channel, ms, snaps, snaps * 1.02375 / ms * 100.0, demod.stats.sync - base.sync, demod.stats.sfd - base.sfd,
           demod.stats.good - base.good, demod.stats.bad_fcs - base.bad_fcs, demod.stats.aborted - base.aborted);
}


/* ---- continuous receive: the two halves rotated under a running ring -------------------------- */
/*
 * Port of the S3 loop (firmware/components/sdr_radio/src/sdr_rt.c, rx_start and rx_block; MIT parts from
 * daniloc/esp32s3-zigbee-sdr, notice in firmware/components/README.md). The engine writes a ring of 8192
 * samples into the half that MAC_DUMP_MODE selects, at the ring position; the processor reads the other
 * half. Sentinels written ahead of the planned switch show where the engine really left a half.
 */
#define RING HALF
#define BLOCK 1024u
#define FRAME_BLOCK 256u
#define MARKS 48u
#define MARK 0xa5a0055au /* samples have 0 or 2 in bits 31:28 */
#define CYC_SAMPLE 15u
#define NFRAMES 64u

static struct {
    uint32_t us, short_blocks;
    /* results */
    uint32_t blocks, late_blocks, lag_max, seam_bad, stalls, overruns, over, gain_other;
    uint32_t feed_max, loop_max, end_late_max, end_late_min, ends;
    uint64_t feed_sum, loop_sum, samples, end_late_sum, cycles;
    int64_t dc_i, dc_q, power;
    uint32_t power_n, clip, stat_max;
} L;
static struct {
    uint32_t from, target, mark_at[2], ahb_base, now_base;
    unsigned active;
    bool marked[2];
} lg;
static struct {
    uint8_t len, ok, lqi;
    uint16_t err;
    uint32_t end;
    uint8_t psdu[ZB_PSDU_MAX];
} lframes[NFRAMES];
static unsigned lcount, lseen, lgood;
static TaskHandle_t main_task;
/* Acknowledgements from the receive loop: the frame end fixes the cycle at which the first chip is due. */
static struct {
    bool on;
    volatile bool pending;
    uint8_t seq;
    uint32_t due, sent, missed, build_max;
    int32_t start_min, start_max;
    int64_t start_sum;
} A;
static void ack_send(void);

static inline uint32_t *half_of(unsigned h) { return (uint32_t *)0x3ffe8000 + h * HALF; }
static inline void IRAM_ATTR select_half(unsigned h)
{
    _DPORT_REG_WRITE(DPORT_IRAM_DRAM_AHB_SEL_REG, lg.ahb_base | ((h ? 1u : 2u) << DPORT_MAC_DUMP_MODE_S));
}

static IRAM_ATTR bool listen_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    if (ev->kind != ZB_DEMOD_EV_END)
        return true;
    /* How far the capture is past the frame end when the MAC would hear of it. */
    const uint32_t now = lg.from + ((rd(DUMP_INDEX) - lg.from) & (RING - 1u));
    const uint32_t late = now - ev->sample;
    L.ends++;
    L.end_late_sum += late;
    if (late > L.end_late_max)
        L.end_late_max = late;
    if (late < L.end_late_min)
        L.end_late_min = late;
    lseen++;
    lgood += ev->fcs_ok;
    if (A.on && ev->fcs_ok && ev->len >= 5 && (ev->psdu[0] & 0x20u) && (ev->psdu[0] & 7u) != 2u) {
        const uint32_t left = late < ZB_TURNAROUND_US * 16u ? ZB_TURNAROUND_US * 16u - late : 0u;
        A.due = esp_cpu_get_cycle_count() + left * CYC_SAMPLE;
        A.seq = ev->psdu[2];
        A.pending = true;
    }
    if (lcount < NFRAMES) {
        lframes[lcount].len = ev->len;
        lframes[lcount].ok = ev->fcs_ok;
        lframes[lcount].lqi = ev->lqi;
        lframes[lcount].err = ev->chip_err_x16;
        lframes[lcount].end = ev->sample;
        memcpy(lframes[lcount].psdu, ev->psdu, ev->len);
        lcount++;
    }
    return true;
}

static IRAM_ATTR void mark(unsigned h, uint32_t end)
{
    uint32_t *w = half_of(h) + (end & (RING - 1u));
    for (unsigned k = 0; k < MARKS; k++)
        w[k] = MARK;
    lg.mark_at[h] = end;
    lg.marked[h] = true;
}

static IRAM_ATTR uint32_t grid_after(uint32_t s, uint32_t step)
{
    uint32_t t = (s & ~(step - 1u)) + step;
    return t - s < step / 4u ? t + step : t;
}

static IRAM_ATTR void listen_start(void)
{
    wr(DUMP_CTRL, 0);
    lg.active = 0;
    select_half(0);
    const uint32_t ctrl = BIT(17) | BIT(16) | RING;
    wr(DUMP_CTRL, ctrl);
    wr(DUMP_CTRL, ctrl | BIT(31));
    const uint32_t at = rd(DUMP_INDEX) & (RING - 1u);
    lg.from = (((lg.from + 2u * RING) & ~(RING - 1u)) | at) + 4u;
    lg.target = grid_after(lg.from, BLOCK);
    lg.marked[0] = false;
    mark(1, lg.target + BLOCK);
    zb_demod_reset(&demod);
}

static IRAM_ATTR void listen_block(void)
{
    uint32_t target = lg.target, end;
    if (L.short_blocks && zb_demod_frame_end(&demod, &end)) {
        const int32_t d = (int32_t)(end + ZB_DEMOD_LOOKAHEAD - lg.from);
        const uint32_t cut = lg.from + (uint32_t)(d < 32 ? 32 : d);
        if ((int32_t)(cut - target) < 0)
            target = cut;
    }
    const uint32_t want = target - lg.from;
    const uint32_t entered = esp_cpu_get_cycle_count();
    for (;;) {
        const uint32_t have = (rd(DUMP_INDEX) - lg.from) & (RING - 1u);
        if (have >= want && have < RING - 64u)
            break;
        if (esp_cpu_get_cycle_count() - entered > want * CYC_SAMPLE + 300u * CYC_US) {
            L.stalls++;
            listen_start();
            return;
        }
    }
    const unsigned h = lg.active, next = 1u - h;
    select_half(next);
    const uint32_t switched = esp_cpu_get_cycle_count();
    const uint32_t late = ((rd(DUMP_INDEX) - lg.from) & (RING - 1u)) - want;
    uint32_t *const words = half_of(h);
    uint32_t extra = late > 3u ? late - 3u : 0u, gap = late + 2u - extra;
    if (lg.marked[h] && lg.mark_at[h] == target && late < MARKS) {
        const uint32_t *tail = words + (target & (RING - 1u));
        while (esp_cpu_get_cycle_count() - switched < 6u * CYC_SAMPLE) {
        }
        uint32_t n = 0;
        while (n < MARKS && tail[n] != MARK)
            n++;
        if (n > late + 1u || n + 3u < late)
            L.seam_bad++;
        else
            extra = n, gap = 0;
    }
    if (want > BLOCK * 3u / 4u) {
        if (late > L.lag_max)
            L.lag_max = late;
        if (late > MARKS)
            L.late_blocks++;
    }
    const uint32_t count = want + extra, first = lg.from;
    lg.active = next;
    lg.from = first + count + gap;
    const uint32_t step = L.short_blocks && zb_demod_frame_end(&demod, &end) ? FRAME_BLOCK : BLOCK;
    lg.target = grid_after(lg.from, step);
    if (((lg.target + step - first) & (RING - 1u)) >= count)
        mark(h, lg.target + step);
    else
        lg.marked[h] = false;

    uint32_t fed_total = 0;
    for (uint32_t k = 0; k < count;) {
        const uint32_t at = (first + k) & (RING - 1u);
        const uint32_t n = count - k < RING - at ? count - k : RING - at;
        const uint32_t fed = esp_cpu_get_cycle_count();
        (void)zb_demod_feed(&demod, words + at, n, first + k);
        fed_total += esp_cpu_get_cycle_count() - fed;
        k += n;
    }
    /* Sparse statistics on what was received: every 16th block, every 15th sample, and like the energy
     * measurement of the S3 loop not inside a frame, where every cycle counts. */
    if ((L.blocks & 15u) == 0u && !zb_demod_in_frame(&demod)) {
        for (uint32_t k = 8; k + 8u < count; k += 15u) {
            const uint32_t w = words[(first + k) & (RING - 1u)];
            const int i = rx_i(w), q = rx_q(w);
            L.dc_i += i, L.dc_q += q, L.power += i * i + q * q;
            L.power_n++;
            L.clip += i >= 511 || i <= -512 || q >= 511 || q <= -512;
            if (gain >= 0 && ((w >> 20) & 127u) != (unsigned)gain)
                L.gain_other++;
        }
    }
    L.blocks++;
    L.samples += count + gap;
    if (!((L.blocks - 1u) & 15u)) { /* what the statistics above cost */
        const uint32_t c = esp_cpu_get_cycle_count() - switched - fed_total;
        if (c > L.stat_max)
            L.stat_max = c;
    }
    L.feed_sum += fed_total;
    if (fed_total > L.feed_max)
        L.feed_max = fed_total;
    const uint32_t cost = esp_cpu_get_cycle_count() - switched;
    L.loop_sum += cost;
    if (cost > L.loop_max)
        L.loop_max = cost;
    if (cost > count * CYC_SAMPLE)
        L.over++;
}

static void listen_task(void *arg)
{
    (void)arg;
    const uint32_t us = L.us, sb = L.short_blocks;
    memset(&L, 0, sizeof L);
    L.us = us, L.short_blocks = sb, L.end_late_min = UINT32_MAX;
    demod.cb = listen_event;
    uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    engine_begin(2);
    lg.ahb_base = saved.owner & ~(uint32_t)DPORT_MAC_DUMP_MODE_M;
    listen_start();
    /* The cycle counter wraps after 17.9 s: count whole milliseconds. */
    uint32_t last = esp_cpu_get_cycle_count(), ms = 0, c0 = last;
    while (ms * 1000u < us) {
        listen_block();
        if (A.pending) {
            ack_send();
            listen_start();
        }
        while (esp_cpu_get_cycle_count() - last >= 1000u * CYC_US)
            last += 1000u * CYC_US, ms++;
    }
    L.cycles = (uint64_t)ms * 1000u * CYC_US + (esp_cpu_get_cycle_count() - last);
    (void)c0;
    wr(DUMP_CTRL, 0);
    engine_end();
    XTOS_RESTORE_INTLEVEL(irq);
    demod.cb = on_event;
    zb_demod_reset(&demod);
    xTaskNotifyGive(main_task);
    vTaskDelete(NULL);
}

static void cmd_listen(unsigned ms, unsigned short_blocks, bool quiet, bool ack);

static bool tx_allowed(unsigned n);

static void cmd_listen(unsigned ms, unsigned short_blocks, bool quiet, bool ack)
{
    if (ack && !tx_allowed(0))
        return;
    memset(&A, 0, sizeof A);
    A.on = ack;
    A.start_min = INT32_MAX, A.start_max = INT32_MIN;
    zb_demod_stats_t base = demod.stats;
    L.us = ms * 1000u;
    L.short_blocks = short_blocks;
    lcount = lseen = lgood = 0;
    main_task = xTaskGetCurrentTaskHandle();
    xTaskCreatePinnedToCore(listen_task, "listen", 4096, NULL, 20, NULL, 1);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (unsigned f = 0; f < lcount && !quiet; f++) {
        printf("F len=%u fcs=%d lqi=%u chiperr16=%u end=%" PRIu32, lframes[f].len, lframes[f].ok, lframes[f].lqi,
               lframes[f].err, lframes[f].end);
        if (print_frames) {
            printf(" psdu=");
            for (unsigned k = 0; k < lframes[f].len; k++)
                printf("%02x", lframes[f].psdu[k]);
        } else {
            printf(" fcf=%02x%02x seq=%02x", lframes[f].psdu[1], lframes[f].psdu[0], lframes[f].psdu[2]);
        }
        printf("\n");
    }
    const double n = L.power_n ? L.power_n : 1, di = (double)L.dc_i / n, dq = (double)L.dc_q / n;
    printf("listen ch=%d gain=%d lpf=%d %ums: blocks=%" PRIu32 " samples=%" PRIu64 " rate=%.4f MS/s late_blocks=%" PRIu32
           " lag_max=%" PRIu32 " seam_bad=%" PRIu32 " stalls=%" PRIu32 " over=%" PRIu32 "\n",
           channel, gain, lpf, ms, L.blocks, L.samples, (double)L.samples * CYC_US / (double)L.cycles, L.late_blocks,
           L.lag_max, L.seam_bad, L.stalls, L.over);
    printf("listen cost: feed avg=%.0f max=%" PRIu32 " loop avg=%.0f max=%" PRIu32 " cycles per block (a 1024-sample block "
           "lasts 15360), statistics block overhead max=%" PRIu32 "\n",
           (double)L.feed_sum / (L.blocks ? L.blocks : 1), L.feed_max, (double)L.loop_sum / (L.blocks ? L.blocks : 1),
           L.loop_max, L.stat_max);
    printf("listen signal: dc=%.1f,%.1f power=%.1fdB clip=%" PRIu32 "/%" PRIu32 " gain_other=%" PRIu32 "\n", di, dq,
           (double)db((float)((double)L.power / n - di * di - dq * dq)), L.clip, L.power_n, L.gain_other);
    printf("listen frames: sync=%" PRIu32 " sfd=%" PRIu32 " good=%" PRIu32 " bad=%" PRIu32 " aborted=%" PRIu32, demod.stats.sync - base.sync,
           demod.stats.sfd - base.sfd, demod.stats.good - base.good, demod.stats.bad_fcs - base.bad_fcs,
           demod.stats.aborted - base.aborted);
    if (L.ends)
        printf(" end_late samples min=%" PRIu32 " avg=%.0f max=%" PRIu32, L.end_late_min, (double)L.end_late_sum / L.ends,
               L.end_late_max);
    printf("\n");
    if (A.on)
        printf("listen acks: sent=%" PRIu32 ", first chip after the frame end min=%" PRId32 " avg=%.1f max=%" PRId32
               " us (192 wanted), started late %" PRIu32 ", building the chips took at most %" PRIu32 " us\n",
               A.sent, A.sent ? A.start_min : 0, A.sent ? (double)A.start_sum / A.sent : 0.0, A.sent ? A.start_max : 0,
               A.missed, A.build_max / CYC_US);
    A.on = false;
}

/* Noise against the gain index, as M1 did on the S3. The quietest snapshot is the one to read: traffic only
 * ever adds. */
static void cmd_gains(unsigned bursts, unsigned step)
{
    int back = gain;
    for (int g = 0; g <= (int)gain_max; g += (int)(step ? step : 4)) {
        gain = g;
        apply_gain();
        float wide = 0, narrow = 0, minw = 1e9f, minn = 1e9f, di = 0, dq = 0;
        int peak = 0, clip = 0, gmin = 255, gmax = 0;
        unsigned good = 0;
        for (unsigned b = 0; b < bursts; b++) {
            unsigned us;
            if (!snapshot(16380, 3, &us, NULL, NULL))
                continue;
            stats_t s;
            measure(16380, &s);
            wide += s.wide, narrow += s.narrow, clip += s.clip, good++, di += s.i, dq += s.q;
            if (s.wide < minw)
                minw = s.wide;
            if (s.narrow < minn)
                minn = s.narrow;
            if (s.peak > peak)
                peak = s.peak;
            if (s.gmin < gmin)
                gmin = s.gmin;
            if (s.gmax > gmax)
                gmax = s.gmax;
            vTaskDelay(pdMS_TO_TICKS(3));
        }
        const float n = good ? (float)good : 1.0f;
        printf("G ch=%d gain=%d lpf=%d wide mean=%.1fdB min=%.1fdB narrow mean=%.1fdB min=%.1fdB dc=%.1f,%.1f peak=%d "
               "clip=%d field=%d..%d n=%u\n",
               channel, g, lpf, (double)db(wide / n), (double)db(minw), (double)db(narrow / n), (double)db(minn),
               (double)(di / n), (double)(dq / n), peak, clip, gmin, gmax, good);
    }
    gain = back;
    apply_gain();
}

/* ---- transmit probes --------------------------------------------------------------------------- */
/*
 * THESE TRANSMIT. The front-end sequence is rebuilt from the vendor's txcal_debuge_mode, fcc_bt_force_tx_tone
 * and set_tx_gain_table (docs/research/09-esp32-wroom-32e.md, section 3); the samples come from the playback
 * engine at 0x60033d98. Uncalibrated and without compliance testing: only on a channel the owner of the
 * board has agreed to, at the lowest gain that the experiment needs, in short bursts.
 */
#define TX_BURSTS_MAX 5000u /* per boot */
extern void rom_pbus_debugmode(void);
extern void rom_stop_tx_tone(int which);
extern void rom_start_tx_tone_step(int en1, int step1, int att1, int en2, int step2, int att2);
extern void ram_pbus_xpd_tx_on(uint16_t pa, uint16_t bb);
extern void rom_pbus_xpd_tx_on(int pa, int bb);
extern void ram_set_txclk_en(uint8_t en);
extern void set_tx_gain_table(uint16_t pa, uint16_t bb);
extern uint8_t force_tx_gain_en;
#define FE_GAIN 0x3ff46000u /* 1 = force index, 17:10 forced index, 25:18 base of the Wi-Fi gain entries */
#define FE_CTRL 0x3ff460a0u /* 9:8 RX, 11:10 TX, 17:16 TX clock; 2 = forced off, 3 = forced on, 0 = automatic */

static int tx_channel = -1;   /* set with "txallow N" after the owner agreed to channel N */
static unsigned tx_variant;   /* 0 debug mode + forced TX; 1 work mode + forced TX (S3 order); 2 debug mode only;
                                 3 as 0 with [13:12] = 3 */
static unsigned tx_settle_us = 25, tx_bursts, tx_dac_mode;
static uint32_t tx_dac_extra; /* further bits for the playback control, for experiments */
static unsigned tx_mem_mode = 3; /* MAC_DUMP_MODE while playing */
static unsigned tx_prep;         /* 1 force_wifi_mode, 2 front-end path reset, 4 all modem clocks, 8 0x3ff450cc bit 22 */
extern void force_wifi_mode(int on);
extern void unforce_wifi_mode(void);
static uint32_t fe_ctrl_saved, tx_on_cycles, tx_off_cycles;
static uint8_t gain_en_saved;

/* Register changes around a burst, for bits that other chips' vendor code sets and this chip's never does.
 * when 0: before tx_on; 1: after it, before the engine is armed. Undone after the burst. */
static struct {
    uint32_t addr, mask, value, saved, seen;
    unsigned when;
} tweaks[4];
static unsigned ntweaks;

static void tweaks_apply(unsigned when)
{
    for (unsigned k = 0; k < ntweaks; k++)
        if (tweaks[k].when == when) {
            tweaks[k].saved = rd(tweaks[k].addr);
            wr(tweaks[k].addr, (tweaks[k].saved & ~tweaks[k].mask) | (tweaks[k].value & tweaks[k].mask));
            tweaks[k].seen = rd(tweaks[k].addr);
        }
}

static void tweaks_undo(void)
{
    for (unsigned k = ntweaks; k-- > 0;)
        wr(tweaks[k].addr, (rd(tweaks[k].addr) & ~tweaks[k].mask) | (tweaks[k].saved & tweaks[k].mask));
}

static void tweaks_print(void)
{
    for (unsigned k = 0; k < ntweaks; k++)
        printf("tweak %u when=%u %08" PRIx32 " mask=%08" PRIx32 " value=%08" PRIx32 ": was %08" PRIx32 ", read %08" PRIx32
               " during the burst, %08" PRIx32 " now\n",
               k, tweaks[k].when, tweaks[k].addr, tweaks[k].mask, tweaks[k].value, tweaks[k].saved, tweaks[k].seen,
               rd(tweaks[k].addr));
}

/* Registers that say who owns the transmit path; read in the receive state and once inside a burst. */
static const uint32_t state_regs[] = {0x3ff00024u, 0x3ff000ccu, 0x3ff5c080u, 0x3ff450ccu, 0x3ff450dcu, 0x3ff450ecu,
                                      0x3ff450f4u, 0x3ff46000u, 0x3ff46090u, 0x3ff46094u, 0x3ff4609cu, 0x3ff460a0u,
                                      0x3ff441c4u, 0x3ff73d40u};
#define NSTATE (sizeof state_regs / sizeof state_regs[0])
static uint32_t state_seen[NSTATE];

static void state_read(void)
{
    for (unsigned k = 0; k < NSTATE; k++)
        state_seen[k] = state_regs[k] < 0x3ff01000u ? DPORT_REG_READ(state_regs[k]) : rd(state_regs[k]);
}

static void state_print(const char *tag)
{
    printf("%s", tag);
    for (unsigned k = 0; k < NSTATE; k++)
        printf(" %05" PRIx32 "=%08" PRIx32, state_regs[k] & 0xfffffu, state_seen[k]);
    printf("\n");
}

static void tx_on(unsigned pa, unsigned bb)
{
    const uint32_t c = esp_cpu_get_cycle_count();
    pa &= 0x7fu;
    bb &= 0x1ffu;
    fe_ctrl_saved = rd(FE_CTRL);
    rom_stop_tx_tone(0);
    gain_en_saved = force_tx_gain_en;
    force_tx_gain_en = 1;
    set_tx_gain_table((uint16_t)pa, (uint16_t)bb);
    uint32_t g = rd(FE_GAIN);
    wr(FE_GAIN, (g & ~(0xffu << 10)) | (((g >> 18) & 0xffu) << 10));
    wr(FE_GAIN, rd(FE_GAIN) | 2u);
    const unsigned core = tx_variant & 3u;
    if (core != 1)
        rom_pbus_debugmode();
    if (tx_variant & 4u) /* the ROM version leaves the DC-offset registers alone */
        rom_pbus_xpd_tx_on((int)pa, (int)bb);
    else
        ram_pbus_xpd_tx_on((uint16_t)pa, (uint16_t)bb);
    ram_set_txclk_en(1);
    if (core != 2)
        wr(FE_CTRL, (rd(FE_CTRL) & ~0xf00u) | 0xe00u);
    if (core == 3)
        wr(FE_CTRL, rd(FE_CTRL) | 0x3000u);
    esp_rom_delay_us(tx_settle_us);
    tx_on_cycles = esp_cpu_get_cycle_count() - c;
}

static void tx_off(void)
{
    const uint32_t c = esp_cpu_get_cycle_count();
    wr(FE_CTRL, (rd(FE_CTRL) & ~0xc00u) | 0x800u);
    esp_rom_delay_us(1);
    rom_pbus_xpd_tx_off();
    rom_stop_tx_tone(0);
    ram_set_txclk_en(0);
    wr(FE_GAIN, rd(FE_GAIN) & ~2u);
    wr(FE_CTRL, (rd(FE_CTRL) & ~0x33f00u) | (fe_ctrl_saved & 0x33f00u));
    force_tx_gain_en = gain_en_saved;
    rom_pbus_workmode();
    rom_pbus_xpd_tx_off();
    rom_pbus_xpd_rx_on(1);
    rom_set_rxclk_en(1);
    apply_gain();
    tx_off_cycles = esp_cpu_get_cycle_count() - c;
}

static bool tx_allowed(unsigned n)
{
    if (channel != tx_channel) {
        printf("tx refused: channel %d is not the agreed one (txallow)\n", channel);
        return false;
    }
    if (tx_bursts + n > TX_BURSTS_MAX) {
        printf("tx refused: limit of %u bursts per boot\n", TX_BURSTS_MAX);
        return false;
    }
    return true;
}

/* Play `count` words from the capture area `n` times, `gap_ms` apart. value: extra bits for the control. */
static void tx_play(unsigned n, unsigned count, unsigned pa, unsigned bb, unsigned gap_ms, unsigned mode,
                    uint32_t value)
{
    unsigned done = 0;
    uint32_t us_sum = 0, us_max = 0;
    for (unsigned k = 0; k < n; k++) {
        uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
        (void)mode;
        if (tx_prep & 4u)
            DPORT_REG_WRITE(0x3ff000ccu, 0xffffffffu);
        if (tx_prep & 1u)
            force_wifi_mode(1);
        engine_begin(tx_mem_mode);
        if (tx_prep & 8u)
            wr(0x3ff450ccu, rd(0x3ff450ccu) | BIT(22));
        tweaks_apply(0);
        tx_on(pa, bb);
        tweaks_apply(1);
        if (k == 0)
            state_read();
        if (tx_prep & 2u) {
            wr(0x3ff450ecu, rd(0x3ff450ecu) & ~(3u << 25));
            esp_rom_delay_us(1);
            wr(0x3ff450ecu, rd(0x3ff450ecu) | (3u << 25));
        }
        /* How to start the engine is not known for this chip. tx_dac_mode: 0 run bit only; 1 bit 19 held (the
         * vendor's dactrig on the S2 and S3 writes it as a level); 2 bit 19 pulsed 20 us after arming (what the
         * S3 driver does); +4: bits 27:20 = count & 0xff, as dactrig writes them. */
        if (tx_dac_mode & 4u)
            value |= (count & 0xffu) << 20;
        value |= tx_dac_extra;
        wr(DAC_GUESS, 0);
        wr(DAC_GUESS, value | count);
        const uint32_t c = esp_cpu_get_cycle_count();
        bool ok = false;
        if ((tx_dac_mode & 3u) == 1u) {
            wr(DAC_GUESS, value | count | BIT(19));
            wr(DAC_GUESS, value | count | BIT(19) | BIT(31));
            while (esp_cpu_get_cycle_count() - c < (count / 40u + 5u) * CYC_US)
                ok = ok || (rd(DAC_GUESS) & BIT(18)) != 0;
        } else {
            wr(DAC_GUESS, value | count | BIT(31));
            if ((tx_dac_mode & 3u) == 2u) {
                esp_rom_delay_us(20);
                wr(DAC_GUESS, value | count | BIT(31) | BIT(19));
                wr(DAC_GUESS, value | count | BIT(31));
            }
            while (esp_cpu_get_cycle_count() - c < 2000u * CYC_US)
                if (rd(DAC_GUESS) & BIT(18)) {
                    ok = true;
                    break;
                }
        }
        const uint32_t us = (esp_cpu_get_cycle_count() - c) / CYC_US;
        wr(DAC_GUESS, 0);
        tx_off();
        tweaks_undo();
        if (tx_prep & 8u)
            wr(0x3ff450ccu, rd(0x3ff450ccu) & ~BIT(22));
        engine_end();
        if (tx_prep & 1u)
            unforce_wifi_mode();
        XTOS_RESTORE_INTLEVEL(irq);
        tx_bursts++;
        done += ok;
        us_sum += us;
        if (us > us_max)
            us_max = us;
        vTaskDelay(pdMS_TO_TICKS(gap_ms ? gap_ms : 1));
    }
    printf("tx ch=%d variant=%u pa=0x%x bb=0x%x mode=%u count=%u: %u bursts, done in %u, play avg=%" PRIu32 "us max=%" PRIu32
           "us, tx_on=%" PRIu32 "us tx_off=%" PRIu32 "us, dac_mode=%u, bursts this boot=%u\n",
           channel, tx_variant, pa, bb, mode, count, n, done, n ? us_sum / n : 0, us_max, tx_on_cycles / CYC_US,
           tx_off_cycles / CYC_US, tx_dac_mode, tx_bursts);
    if (n)
        state_print("tx state");
    tweaks_print();
}

static zb_mod_wave_t wave;
static zb_mod_t txmod;

/* n frames of 5 octets with the reserved frame type 7, which no receiver answers: 07 00 seq FCS. */
static void cmd_txframe(unsigned n, unsigned pa, unsigned bb, unsigned amp, unsigned seq, unsigned gap_ms,
                        unsigned mode)
{
    if (n > 200)
        n = 200;
    if (!tx_allowed(n))
        return;
    uint8_t psdu[5] = {0x07, 0x00, (uint8_t)seq, 0, 0};
    zb_psdu_set_fcs(psdu, sizeof psdu);
    zb_mod_wave_init(&wave, (int)amp, false, NULL);
    if (!zb_mod_init(&txmod, &wave, psdu, sizeof psdu))
        return;
    const uint32_t count = zb_mod_samples(&txmod) + ZB_MOD_TAIL;
    fill(0);
    zb_mod_render(&txmod, 0, (uint32_t *)(uintptr_t)mem, count);
    printf("txframe seq=%02x amp=%u words=%" PRIu32 "\n", seq & 255u, amp, count);
    tx_play(n, count, pa, bb, gap_ms, mode, 0);
}

/* n bursts of a complex tone, 16,380 samples each. half1_khz: another tone in the upper half, to see which
 * memory the engine plays. */
static void cmd_txtone(unsigned n, unsigned pa, unsigned bb, unsigned amp, int khz, int half1_khz, unsigned mode,
                       unsigned gap_ms)
{
    if (n > 2000)
        n = 2000;
    if (!tx_allowed(n))
        return;
    for (unsigned j = 0; j < WORDS; j++) {
        const int f = (half1_khz && j >= HALF) ? half1_khz : khz;
        const float ph = 6.2831853f * (float)f * 1000.0f * (float)j / 40e6f;
        mem[j] = zb_port_tx_word((int32_t)lroundf((float)amp * cosf(ph)), (int32_t)lroundf((float)amp * sinf(ph)));
    }
    tx_play(n, 16380, pa, bb, gap_ms, mode, 0);
}

/* Reference: n bursts of the vendor's own tone generator, 400 us each, 1 ms apart, through the same
 * front-end sequence. att is in quarter dB below full scale, step its frequency setting. */
static void cmd_txvt(unsigned n, unsigned pa, unsigned bb, unsigned att, unsigned step)
{
    if (n > 2000)
        n = 2000;
    if (!tx_allowed(n))
        return;
    for (unsigned k = 0; k < n; k++) {
        uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
        tx_on(pa, bb);
        rom_start_tx_tone_step(1, (int)step, (int)att, 0, 0, 0);
        esp_rom_delay_us(400);
        rom_stop_tx_tone(0);
        tx_off();
        XTOS_RESTORE_INTLEVEL(irq);
        tx_bursts++;
        vTaskDelay(1);
    }
    printf("tx ch=%d variant=%u pa=0x%x bb=0x%x vendor tone att=%u step=%u: %u bursts of 400us, tone regs %08" PRIx32
           " %08" PRIx32 ", bursts this boot=%u\n",
           channel, tx_variant, pa, bb, att, step, n, rd(0x3ff460b8u), rd(0x3ff460bcu), tx_bursts);
}

/* Capture data source `source` (bits 20 up of the capture control; 0 is the receiver) while the playback
 * engine plays a 1 MHz tone. txon 0: the transmit chain stays off and nothing is radiated. Playback reads
 * 2.5 times faster than capture writes, so it stays ahead of the words that capture overwrites. */
static bool loop_marks; /* fill with a mark instead of the tone, and list the words that the capture left */

static void cmd_txloop(unsigned source, unsigned txon, unsigned pa, unsigned bb, unsigned play, uint32_t lanes)
{
    if (txon && !tx_allowed(1))
        return;
    const unsigned n = 4096;
    for (unsigned j = 0; j < WORDS; j++) {
        const float ph = 6.2831853f * 1e6f * (float)j / 40e6f;
        mem[j] = zb_port_tx_word((int32_t)lroundf(230.0f * cosf(ph)), (int32_t)lroundf(230.0f * sinf(ph)));
    }
    if (loop_marks)
        fill(MARK);
    uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    engine_begin(3);
    if (lanes) /* other bytes of the bus that the capture taps; the vendor only ever selects 0, 1, 2, 3 */
        wr(DUMP_LANES, lanes);
    if (txon) {
        tx_on(pa, bb);
        tx_bursts++;
        if (txon == 2) /* own receiver forced on as well: looks for our signal leaking back */
            wr(FE_CTRL, rd(FE_CTRL) | 0x300u);
    }
    wr(DAC_GUESS, 0);
    wr(DAC_GUESS, 16380u);
    if (play == 1)
        wr(DAC_GUESS, 16380u | BIT(31));
    if (play >= 2 && txon) /* the vendor's tone generator at the carrier, attenuation play quarter dB */
        rom_start_tx_tone_step(1, 0, (int)play, 0, 0, 0);
    const uint32_t ctrl = n | BIT(16) | (source << 20);
    wr(DUMP_CTRL, ctrl | BIT(31));
    const uint32_t c = esp_cpu_get_cycle_count();
    wr(DUMP_CTRL, ctrl | BIT(31) | BIT(19));
    wr(DUMP_CTRL, ctrl | BIT(31));
    while (!(rd(DUMP_CTRL) & BIT(18)) && esp_cpu_get_cycle_count() - c < 2000u * CYC_US) {
    }
    const uint32_t cap = rd(DUMP_CTRL), dac = rd(DAC_GUESS), index = rd(DUMP_INDEX);
    while (play == 1 && !(rd(DAC_GUESS) & BIT(18)) && esp_cpu_get_cycle_count() - c < 2000u * CYC_US) {
    }
    if (play >= 2 && txon)
        rom_stop_tx_tone(0);
    wr(DAC_GUESS, 0);
    wr(DUMP_CTRL, 0);
    if (txon)
        tx_off();
    engine_end();
    XTOS_RESTORE_INTLEVEL(irq);
    if (loop_marks) {
        unsigned left = 0, runs = 0, first = 0, last = 0, longest = 0, run = 0;
        for (unsigned k = 0; k < n; k++) {
            if (mem[k] == MARK) {
                if (!left++)
                    first = k;
                last = k;
                if (!run++)
                    runs++;
                if (run > longest)
                    longest = run;
            } else
                run = 0;
        }
        unsigned beyond = 0;
        for (unsigned k = n; k < WORDS; k++)
            beyond += mem[k] != MARK;
        printf("txloop marks txon=%u play=%u: cap=%08" PRIx32 " dac=%08" PRIx32 " index=%" PRIu32
               ", of %u words %u not written, in %u runs, longest %u, first %u, last %u; %u words written beyond\n",
               txon, play, cap, dac, index, n, left, runs, longest, first, last, beyond);
        return;
    }
    /* Power at +1 MHz, -1 MHz and at +3 MHz for comparison; 16 samples per cycle at 16 MS/s. */
    float acc[3][2] = {{0}};
    static const int cyc[3] = {1, -1, 3};
    float di = 0, dq = 0, pw = 0;
    for (unsigned k = 0; k < n; k++) {
        const int ii = rx_i(mem[k]), qi = rx_q(mem[k]);
        const float i = (float)ii, q = (float)qi;
        di += i, dq += q, pw += i * i + q * q;
        for (unsigned t = 0; t < 3; t++) {
            const float ph = -6.2831853f * (float)cyc[t] * (float)(k & 15u) / 16.0f;
            const float co = cosf(ph), si = sinf(ph);
            acc[t][0] += i * co - q * si;
            acc[t][1] += i * si + q * co;
        }
    }
    const float fn = (float)n;
    printf("txloop lanes=%08" PRIx32 " source=%u txon=%u play=%u pa=0x%x bb=0x%x: cap=%08" PRIx32 " dac=%08" PRIx32
           " dc=%.1f,%.1f power=%.1fdB tone +1MHz=%.1fdB -1MHz=%.1fdB +3MHz=%.1fdB\n",
           lanes, source, txon, play, pa, bb, cap, dac, (double)(di / fn), (double)(dq / fn), (double)db(pw / fn),
           (double)db((acc[0][0] * acc[0][0] + acc[0][1] * acc[0][1]) / (fn * fn)),
           (double)db((acc[1][0] * acc[1][0] + acc[1][1] * acc[1][1]) / (fn * fn)),
           (double)db((acc[2][0] * acc[2][0] + acc[2][1] * acc[2][1]) / (fn * fn)));
    printf("txloop words %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32 " %08" PRIx32
           " %08" PRIx32 "\n",
           mem[100], mem[101], mem[102], mem[103], mem[104], mem[105], mem[106], mem[107]);
}

/* ---- which memory the playback engine fetches from: time the processor's reads ------------------- */

static IRAM_ATTR uint32_t read_cycles(unsigned half, uint32_t *sum)
{
    const volatile uint32_t *p = mem + half * HALF;
    uint32_t s = 0;
    const uint32_t c = esp_cpu_get_cycle_count();
    for (unsigned j = 0; j < 4096; j++)
        s += p[j];
    *sum = s;
    return esp_cpu_get_cycle_count() - c;
}

/* For each memory owner setting: read 4,096 words of each half with both engines idle, with the playback
 * engine running (16,380 words; rate80: at 80 MS/s) and, as a control, with a capture running at 40 MS/s.
 * txon: with the transmit chain forced on at the lowest gain pair, which radiates the carrier leak. */
static void cmd_fetch(unsigned txon, unsigned rate80, unsigned reps)
{
    static const char *const what[3] = {"idle", "play", "capture"};
    if (reps < 1 || reps > 32)
        reps = 8;
    if (txon && !tx_allowed(4 * 2 * 2 * reps))
        return;
    for (unsigned mode = 0; mode < 4; mode++)
        for (unsigned w = 0; w < 3; w++) {
            if (txon && w == 2)
                continue;
            for (unsigned half = 0; half < 2; half++) {
                uint32_t lo = UINT32_MAX, hi = 0, total = 0, sum = 0, ctl = 0;
                for (unsigned r = 0; r < reps; r++) {
                    DPORT_REG_WRITE(DPORT_IRAM_DRAM_AHB_SEL_REG,
                                    DPORT_REG_READ(DPORT_IRAM_DRAM_AHB_SEL_REG) & ~(uint32_t)DPORT_MAC_DUMP_MODE_M);
                    fill(0x00012345u);
                    uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
                    engine_begin(mode);
                    if (txon && w) {
                        tx_on(0, 0);
                        tx_bursts++;
                    }
                    wr(DAC_GUESS, 0);
                    if (w == 1) {
                        wr(DAC_GUESS, 16380u | (rate80 ? BIT(15) : 0u));
                        wr(DAC_GUESS, 16380u | (rate80 ? BIT(15) : 0u) | BIT(31));
                    } else if (w == 2) {
                        wr(DUMP_CTRL, 16380u | BIT(15) | BIT(31));
                        wr(DUMP_CTRL, 16380u | BIT(15) | BIT(31) | BIT(19));
                        wr(DUMP_CTRL, 16380u | BIT(15) | BIT(31));
                    }
                    const uint32_t c = read_cycles(half, &sum);
                    ctl = w == 2 ? rd(DUMP_CTRL) : rd(DAC_GUESS);
                    wr(DAC_GUESS, 0);
                    wr(DUMP_CTRL, 0);
                    if (txon && w)
                        tx_off();
                    engine_end();
                    XTOS_RESTORE_INTLEVEL(irq);
                    total += c;
                    if (c < lo)
                        lo = c;
                    if (c > hi)
                        hi = c;
                    if (txon)
                        vTaskDelay(1);
                }
                printf("fetch owner=%u %-7s txon=%u half%u: cycles for 4096 reads min=%" PRIu32 " avg=%" PRIu32 " max=%" PRIu32
                       ", sum=%08" PRIx32 " (untouched %08" PRIx32 "), control after=%08" PRIx32 "\n",
                       mode, what[w], (unsigned)(txon && w), half, lo, total / reps, hi, sum,
                       (uint32_t)(4096u * 0x00012345u), ctl);
            }
        }
}

/* Playback and capture at once, to see how the two share the memory. The memory is filled with a mark;
 * afterwards the words that changed are counted per half. owner: MAC_DUMP_MODE. play: words for the playback
 * engine (0: not started). cap: words for the capture (0: its control stays 0). how: 0 16 MS/s, 1 40 MS/s,
 * +2 run bit only without a trigger pulse, +4 the capture is started first. Transmit chain off. */
static void cmd_share(unsigned owner, unsigned play, unsigned cap, unsigned how)
{
    DPORT_REG_WRITE(DPORT_IRAM_DRAM_AHB_SEL_REG,
                    DPORT_REG_READ(DPORT_IRAM_DRAM_AHB_SEL_REG) & ~(uint32_t)DPORT_MAC_DUMP_MODE_M);
    fill(MARK);
    const uint32_t ctrl = (cap & 0x7fffu) | ((how & 1u) ? BIT(15) : BIT(16));
    uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    engine_begin(owner & 3u);
    wr(DAC_GUESS, 0);
    for (unsigned step = 0; step < 2; step++) {
        if ((step == 0) == !(how & 4u)) {
            if (play) {
                wr(DAC_GUESS, play & 0x3fffu);
                wr(DAC_GUESS, (play & 0x3fffu) | BIT(31));
            }
        } else if (cap) {
            wr(DUMP_CTRL, ctrl | BIT(31));
            if (!(how & 2u)) {
                wr(DUMP_CTRL, ctrl | BIT(31) | BIT(19));
                wr(DUMP_CTRL, ctrl | BIT(31));
            }
        }
    }
    const uint32_t c = esp_cpu_get_cycle_count();
    uint32_t cap_us = 0, dac_us = 0;
    while (esp_cpu_get_cycle_count() - c < 1500u * CYC_US) {
        if (!cap_us && (rd(DUMP_CTRL) & BIT(18)))
            cap_us = (esp_cpu_get_cycle_count() - c) / CYC_US;
        if (!dac_us && (rd(DAC_GUESS) & BIT(18)))
            dac_us = (esp_cpu_get_cycle_count() - c) / CYC_US;
    }
    const uint32_t capr = rd(DUMP_CTRL), dacr = rd(DAC_GUESS), index = rd(DUMP_INDEX);
    wr(DAC_GUESS, 0);
    engine_end();
    XTOS_RESTORE_INTLEVEL(irq);
    printf("share owner=%u play=%u cap=%u how=%u: cap=%08" PRIx32 " done after %" PRIu32 "us, dac=%08" PRIx32
           " done after %" PRIu32 "us, index=%" PRIu32 "\n",
           owner, play, cap, how, capr, cap_us, dacr, dac_us, index);
    for (unsigned h = 0; h < 2; h++) {
        unsigned n = 0, first = 0, last = 0, runs = 0;
        bool in = false;
        for (unsigned j = 0; j < HALF; j++) {
            const bool w = mem[h * HALF + j] != MARK;
            if (w) {
                if (!n++)
                    first = j;
                last = j;
                runs += !in;
            }
            in = w;
        }
        printf("share half%u: %u words changed in %u runs, first %u, last %u; words there %08" PRIx32 " %08" PRIx32
               " %08" PRIx32 " %08" PRIx32 "\n",
               h, n, runs, first, last, mem[h * HALF + first], mem[h * HALF + (first + 1) % HALF],
               mem[h * HALF + (first + 2) % HALF], mem[h * HALF + (first + 3) % HALF]);
    }
}

/* ---- analog loop-back: transmit baseband into the own receiver, power amplifier off ---------------- */

extern void rom_loopback_mode_en(int en);
extern void rom_pbus_force_test(uint8_t block, uint8_t reg, uint16_t value);

/* Power per bin of a 256-point transform over the first 4,096 captured words (16 MS/s: 62.5 kHz bins). */
static void spectrum(const char *tag)
{
    static float co[256], pw[256];
    for (unsigned k = 0; k < 256; k++) {
        co[k] = cosf(6.2831853f * (float)k / 256.0f);
        pw[k] = 0;
    }
    float di = 0, dq = 0, total = 0;
    unsigned clipped = 0;
    for (unsigned k = 0; k < 4096; k++) {
        const int ii = rx_i(mem[k]), qi = rx_q(mem[k]);
        di += (float)ii, dq += (float)qi;
        clipped += ii <= -511 || ii >= 510 || qi <= -511 || qi >= 510;
    }
    di /= 4096.0f, dq /= 4096.0f;
    for (unsigned seg = 0; seg < 16; seg++)
        for (unsigned b = 0; b < 256; b++) {
            float re = 0, im = 0;
            for (unsigned k = 0; k < 256; k++) {
                const uint32_t w = mem[seg * 256 + k];
                const int ii = rx_i(w), qi = rx_q(w);
                const float i = (float)ii - di, q = (float)qi - dq;
                const unsigned ph = (b * k) & 255u;
                const float c = co[ph], s = -co[(ph + 192u) & 255u]; /* e^(-j ph): cos, -sin */
                re += i * c - q * s;
                im += i * s + q * c;
            }
            pw[b] += (re * re + im * im) / (256.0f * 256.0f * 16.0f);
        }
    for (unsigned b = 0; b < 256; b++)
        total += pw[b];
    static float sorted[256];
    memcpy(sorted, pw, sizeof sorted);
    for (unsigned a = 1; a < 256; a++) {
        const float v = sorted[a];
        unsigned b = a;
        for (; b > 0 && sorted[b - 1] > v; b--)
            sorted[b] = sorted[b - 1];
        sorted[b] = v;
    }
    float ar = 0, ai = 0; /* mean rotation from one sample to the next: the frequency of a single tone */
    for (unsigned k = 0; k + 1 < 4096; k++) {
        const int i0 = rx_i(mem[k]), q0 = rx_q(mem[k]), i1 = rx_i(mem[k + 1]), q1 = rx_q(mem[k + 1]);
        const float a = (float)i0 - di, b = (float)q0 - dq, c = (float)i1 - di, d = (float)q1 - dq;
        ar += c * a + d * b;
        ai += d * a - c * b;
    }
    printf("%s dc=%.1f,%.1f clipped=%u power without dc=%.1fdB median bin=%.1fdB, rotation %.2f kHz, strongest bins (kHz: dB):",
           tag, (double)di, (double)dq, clipped, (double)db(total), (double)db(sorted[128]),
           (double)(atan2f(ai, ar) * 16000.0f / 6.2831853f));
    for (unsigned t = 0; t < 5; t++) {
        unsigned best = 0;
        for (unsigned b = 1; b < 256; b++)
            if (pw[b] > pw[best])
                best = b;
        printf(" %+.1f: %.1f", (double)((float)(best < 128 ? (int)best : (int)best - 256) * 62.5f), (double)db(pw[best]));
        pw[best] = -1.0f;
    }
    printf("\n");
}

/* rfrx, bb: PBUS (0,1) and (1,1); the ROM's loop-back uses 0x1f9 for the second. gainv: PBUS (1,2).
 * src 0 nothing, 1 the vendor's tone generator (arg = step, 7 dB below full scale), 2 the playback engine
 * with a 1 MHz tone (arg = further control bits). src 3 and 4: the capture cannot run while the engine reads
 * the memory, so the engine plays a 2.5 MHz tone (3) or zeros (4) for 50 us and then the capture's run bit is
 * set: what is still in the receive path at that moment is the first thing stored, at the engine's address;
 * src 5: the same with the vendor's tone on instead; 6: the vendor's tone switched off one register write
 * before the run bit, 7: one write after it (8 to 11 below), which together give the delay of the loop. The register
 * changes of "tweak" apply. src 8 to 11 use the front end's own estimator (registers 0x3ff4607c and
 * 0x3ff460dc on, as the vendor's calibration does) instead of the capture, so the engine keeps the memory:
 * 8 the engine's 2.5 MHz tone, 9 the engine playing zeros, 10 the vendor's tone, 11 nothing.
 * Further fe bits, for what other projects report from the S3: 16 the chain is first keyed with the vendor's
 * tone for 20 us, then the enable bit of all three tone generators is cleared and the rest stays as it is;
 * 32 the same but the tone stays on (control); 64 the memory owner is set to fe bits 9:8 after that
 * keying instead of 3 before it; 0x400 the engine is started with one write; 0x800 bit 19 is pulsed after
 * the start. fe: 8 bits 13:12 of the front-end control set, 1 transmit forced on in the front-end control,
 * 2 receive forced on, 4 no loop-back switch (control). The power amplifier blocks (4,1) and (5,1) stay 0.
 * With fe bit 0 the sequencer is asked for transmit, so that counts as a transmission. */
static struct {
    uint32_t us, dac, fe, owner, tone;
    int32_t i, q, p;
    bool ok;
} est;

static void cmd_lb(unsigned rfrx, unsigned bb, unsigned gainv, unsigned src, unsigned arg, unsigned fe)
{
    if ((fe & 1u) && !tx_allowed(1))
        return;
    const bool direct = src == 12;
    if (direct)
        src = 0;
    for (unsigned j = 0; j < WORDS; j++) {
        const float ph = 6.2831853f * 1e6f * (float)j / 40e6f;
        mem[j] = zb_port_tx_word((int32_t)lroundf(230.0f * cosf(ph)), (int32_t)lroundf(230.0f * sinf(ph)));
    }
    if (src >= 3)
        for (unsigned j = 0; j < WORDS; j++) {
            const float ph = 6.2831853f * 2.5e6f * (float)j / 40e6f;
            mem[j] = (src == 3 || src == 8) ? zb_port_tx_word((int32_t)lroundf(230.0f * cosf(ph)), (int32_t)lroundf(230.0f * sinf(ph)))
                              : 0;
        }
    uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
    engine_begin(3);
    const uint32_t fe_saved = rd(FE_CTRL), fe_gain_saved = rd(FE_GAIN);
    const uint8_t en_saved = force_tx_gain_en;
    rom_stop_tx_tone(0);
    tweaks_apply(0);
    force_tx_gain_en = 1; /* should the sequencer act after all, it finds the lowest gain pair */
    set_tx_gain_table(0, 0);
    wr(FE_GAIN, (fe_gain_saved & ~(0xffu << 10)) | (((fe_gain_saved >> 18) & 0xffu) << 10) | 2u);
    rom_pbus_debugmode();
    rom_pbus_force_test(4, 1, 0);
    rom_pbus_force_test(5, 1, 0);
    rom_pbus_force_test(0, 1, (uint16_t)(rfrx & 0x1ffu));
    rom_pbus_force_test(1, 1, (uint16_t)(bb & 0x1ffu));
    rom_pbus_force_test(1, 2, (uint16_t)(gainv & 0x1ffu));
    if (!(fe & 4u))
        rom_loopback_mode_en(1);
    ram_set_txclk_en(1);
    rom_set_rxclk_en(1);
    if (fe & 1u) {
        wr(FE_CTRL, (rd(FE_CTRL) & ~0xc00u) | 0xc00u);
        tx_bursts++;
    }
    if (fe & 2u)
        wr(FE_CTRL, rd(FE_CTRL) | 0x300u);
    if (fe & 8u)
        wr(FE_CTRL, rd(FE_CTRL) | 0x3000u);
    tweaks_apply(1);
    esp_rom_delay_us(50);
    if (fe & 0x30u) {
        rom_start_tx_tone_step(1, 64, 28, 0, 0, 0);
        esp_rom_delay_us(20);
        if (fe & 0x10u) {
            wr(0x3ff460b8u, rd(0x3ff460b8u) & ~BIT(18));
            wr(0x3ff460bcu, rd(0x3ff460bcu) & ~BIT(18));
            wr(0x3ff460c4u, rd(0x3ff460c4u) & ~BIT(18));
        }
    }
    if (fe & 0x40u)
        DPORT_REG_WRITE(DPORT_IRAM_DRAM_AHB_SEL_REG,
                        (DPORT_REG_READ(DPORT_IRAM_DRAM_AHB_SEL_REG) & ~(uint32_t)DPORT_MAC_DUMP_MODE_M) |
                            (((fe >> 8) & 3u) << DPORT_MAC_DUMP_MODE_S));
    wr(DAC_GUESS, 0);
    if (src == 1)
        rom_start_tx_tone_step(1, (int)arg, 28, 0, 0, 0);
    if (direct) { /* the tone register written directly: arg replaces its bits 9:0 and 31:19 */
        rom_start_tx_tone_step(1, 0, 28, 0, 0, 0);
        wr(0x3ff460b8u, (rd(0x3ff460b8u) & 0x0007fc00u) | (arg & 0xfff803ffu));
    }
    uint32_t fe_regs[12];
    for (unsigned k = 0; k < 12; k++)
        fe_regs[k] = rd(0x3ff460a0u + 4u * k);
    if (src == 2) {
        wr(DAC_GUESS, 16380u | (arg & 0x0ff80000u));
        wr(DAC_GUESS, 16380u | (arg & 0x0ff80000u) | BIT(31));
    }
    const uint32_t fe_during = rd(FE_CTRL), i2c = rom_chip_i2c_readReg(0x67, 1, 0);
    const uint32_t ctrl = 4096u | BIT(16);
    if (src >= 8) {
        if (src == 10)
            rom_start_tx_tone_step(1, 64, 28, 0, 0, 0);
        if (src <= 9) {
            if (!(fe & 0x400u))
                wr(DAC_GUESS, 16380u | (arg & 0x0ff80000u));
            wr(DAC_GUESS, 16380u | (arg & 0x0ff80000u) | BIT(31));
            if (fe & 0x800u) {
                wr(DAC_GUESS, 16380u | (arg & 0x0ff80000u) | BIT(31) | BIT(19));
                wr(DAC_GUESS, 16380u | (arg & 0x0ff80000u) | BIT(31));
            }
        }
        esp_rom_delay_us(20);
        est.fe = rd(FE_CTRL);
        est.owner = DPORT_REG_READ(DPORT_IRAM_DRAM_AHB_SEL_REG);
        est.tone = rd(0x3ff460b8u);
        const uint32_t nest = 4095;
        wr(0x3ff46060u, (rd(0x3ff46060u) & 0xf3ffffffu) | 0x04000000u);
        wr(0x3ff4607cu, (rd(0x3ff4607cu) & 0xffe7ffffu) | 0x00100000u);
        wr(0x3ff4607cu, (rd(0x3ff4607cu) & 0xfffe0003u) | (nest << 2));
        wr(0x3ff4607cu, rd(0x3ff4607cu) | 1u);
        esp_rom_delay_us(1);
        wr(0x3ff4607cu, rd(0x3ff4607cu) | 2u);
        const uint32_t c0 = esp_cpu_get_cycle_count();
        while (!(rd(0x3ff4607cu) >> 31) && esp_cpu_get_cycle_count() - c0 < 3000u * CYC_US) {
        }
        est.us = (esp_cpu_get_cycle_count() - c0) / CYC_US;
        est.ok = (rd(0x3ff4607cu) >> 31) != 0;
        est.dac = rd(DAC_GUESS);
        est.i = (int32_t)rd(0x3ff460dcu), est.q = (int32_t)rd(0x3ff460e0u), est.p = (int32_t)rd(0x3ff460e4u);
        wr(0x3ff4607cu, rd(0x3ff4607cu) & ~2u);
        esp_rom_delay_us(1);
        wr(0x3ff4607cu, rd(0x3ff4607cu) & ~1u);
    } else if (src >= 3) {
        if (src >= 5)
            rom_start_tx_tone_step(1, 64, 28, 0, 0, 0);
        const uint32_t tone = rd(0x3ff460b8u);
        wr(DAC_GUESS, 16380u | (arg & 0x0ff80000u));
        wr(DAC_GUESS, 16380u | (arg & 0x0ff80000u) | BIT(31));
        esp_rom_delay_us(50);
        if (src == 6)
            wr(0x3ff460b8u, tone & ~BIT(18));
        wr(DUMP_CTRL, ctrl | BIT(31));
        if (src == 7)
            wr(0x3ff460b8u, tone & ~BIT(18));
        const uint32_t c0 = esp_cpu_get_cycle_count();
        while (!(rd(DAC_GUESS) & BIT(18)) && esp_cpu_get_cycle_count() - c0 < 2000u * CYC_US) {
        }
    } else {
        wr(DUMP_CTRL, ctrl | BIT(31));
        const uint32_t c = esp_cpu_get_cycle_count();
        wr(DUMP_CTRL, ctrl | BIT(31) | BIT(19));
        wr(DUMP_CTRL, ctrl | BIT(31));
        while (!(rd(DUMP_CTRL) & BIT(18)) && esp_cpu_get_cycle_count() - c < 2000u * CYC_US) {
        }
    }
    const uint32_t cap = rd(DUMP_CTRL), dac = rd(DAC_GUESS);
    rom_stop_tx_tone(0);
    wr(DAC_GUESS, 0);
    wr(DUMP_CTRL, 0);
    wr(FE_CTRL, (rd(FE_CTRL) & ~0xc00u) | 0x800u);
    if (!(fe & 4u))
        rom_loopback_mode_en(0);
    rom_pbus_xpd_tx_off();
    ram_set_txclk_en(0);
    wr(FE_GAIN, fe_gain_saved);
    wr(FE_CTRL, (rd(FE_CTRL) & ~0x33f00u) | (fe_saved & 0x33f00u));
    tweaks_undo();
    force_tx_gain_en = en_saved;
    rom_pbus_workmode();
    rom_pbus_xpd_tx_off();
    rom_pbus_xpd_rx_on(1);
    rom_set_rxclk_en(1);
    apply_gain();
    engine_end();
    XTOS_RESTORE_INTLEVEL(irq);
    printf("lb rfrx=0x%x bb=0x%x gain=0x%x src=%u arg=0x%x fe=%u: cap=%08" PRIx32 " dac=%08" PRIx32 " fe_ctrl=%08" PRIx32
           " i2c 0x67 reg 0=%02" PRIx32 "\n",
           rfrx, bb, gainv, src, arg, fe, cap, dac, fe_during, i2c);
    tweaks_print();
    if (src >= 8) {
        const float nf = 4096.0f, di = (float)est.i / 64.0f / nf, dq = (float)est.q / 64.0f / nf;
        const float total = (float)est.p * 8.0f / nf;
        printf("lb estimator: finished=%d after %" PRIu32 "us, playback control then %08" PRIx32 ", dc=%.1f,%.1f power "
               "with dc=%.1fdB without=%.1fdB (raw %" PRId32 " %" PRId32 " %" PRId32 ")\n",
               est.ok, est.us, est.dac, (double)di, (double)dq, (double)db(total), (double)db(total - di * di - dq * dq),
               est.i, est.q, est.p);
        printf("lb while measuring: front-end control %08" PRIx32 ", memory owner %08" PRIx32 ", tone register %08" PRIx32
               "\n",
               est.fe, est.owner, est.tone);
        return;
    }
    if (src >= 3) {
        /* Captured words carry 2 or 0xb in bits 31:28; the words written before have 0 there. */
        unsigned first = 0;
        while (first < WORDS && !(mem[first] >> 28))
            first++;
        printf("lb tail: first stored word at %u; I,Q of the next 48:", first);
        float early = 0, late = 0;
        for (unsigned k = 0; k < 48 && first + k < WORDS; k++) {
            const int ii = rx_i(mem[first + k]), qi = rx_q(mem[first + k]);
            printf(" %d,%d", ii, qi);
        }
        float mi = 0, mq = 0;
        for (unsigned k = 1024; k < 2048 && first + k < WORDS; k++) {
            const int ii = rx_i(mem[first + k]), qi = rx_q(mem[first + k]);
            mi += (float)ii / 1024.0f, mq += (float)qi / 1024.0f;
        }
        for (unsigned k = 0; k < 2048 && first + k < WORDS; k++) {
            const int ii = rx_i(mem[first + k]), qi = rx_q(mem[first + k]);
            const float pw = ((float)ii - mi) * ((float)ii - mi) + ((float)qi - mq) * ((float)qi - mq);
            if (k < 16)
                early += pw / 16.0f;
            else if (k >= 1024)
                late += pw / 1024.0f;
        }
        printf("\nlb tail: power of the first 16 words %.1fdB, of words 1024 to 2047 %.1fdB (mean %.1f,%.1f removed)\n",
               (double)db(early), (double)db(late), (double)mi, (double)mq);
        return;
    }
    printf("lb registers from 0x3ff460a0:");
    for (unsigned k = 0; k < 12; k++)
        printf(" %08" PRIx32, fe_regs[k]);
    printf("\n");
    spectrum("lb");
}

/* ---- transmit without the playback engine: the tone generator stepped once per chip ---------------- */
/*
 * O-QPSK with half-sine pulses is MSK: a carrier of constant amplitude that turns a quarter of a circle per
 * 0.5 us chip, forwards or backwards. The vendor's tone generator has a frequency word of 11 bits in steps
 * of 38.9 kHz (measured): nine in 0x3ff460b8 bits 8:0 and, when bit 29 of that register is set, two more
 * below them in 0x3ff450a8 bits 1:0 (read from the ROM's rom_start_tx_tone_step). 13 steps are 506 kHz.
 * The processor writes both registers every 120 cycles. Derived from those measurements; other projects
 * report the same method.
 */
#define NCO_TONE 0x3ff460b8u
#define NCO_FINE 0x3ff450a8u
#define NCO_CHIPS_MAX ((6u + ZB_PSDU_MAX) * 64u)
static uint8_t nco_dir[NCO_CHIPS_MAX]; /* 1: the phase turns forwards during this chip period */
static unsigned nco_chips;
static int nco_steps = 13;
static unsigned nco_att = 28, nco_chip_cycles = 120, nco_order;
static bool nco_invert, nco_retune = true;
static uint32_t nco_late, nco_worst;

static void nco_build(const uint8_t *psdu, unsigned len)
{
    uint8_t octets[6 + ZB_PSDU_MAX] = {0, 0, 0, 0, 0xa7, (uint8_t)len};
    memcpy(octets + 6, psdu, len);
    unsigned c = 0;
    bool prev = true;
    for (unsigned o = 0; o < 6 + len; o++)
        for (unsigned half = 0; half < 2; half++) {
            const uint32_t seq = zb_chip_seq(((unsigned)octets[o] >> (4u * half)) & 15u);
            for (unsigned k = 0; k < 32; k++, c++) {
                /* Chip c peaks one chip period after it starts: on the I axis for even c, on Q for odd c.
                 * From the peak of chip c-1 to the peak of chip c the phase turns forwards if both have the
                 * same sign and c is odd, or different signs and c is even. */
                const bool a = (seq >> (31u - k)) & 1u;
                nco_dir[c] = (uint8_t)(((a == prev) == ((c & 1u) != 0)) != nco_invert);
                prev = a;
            }
        }
    nco_chips = c;
}

/* The chain must be on. Interrupts masked by the caller. */
static IRAM_ATTR void nco_emit(void)
{
    const uint32_t base = (rd(NCO_TONE) & 0xf0000000u) | BIT(29) | (((0u - nco_att) & 0xffu) << 10);
    const uint32_t fine0 = rd(NCO_FINE) & ~3u;
    const uint32_t up = (uint32_t)nco_steps, down = 0u - up;
    const uint32_t tone[2] = {base | BIT(18) | ((down >> 2) & 0x1ffu), base | BIT(18) | ((up >> 2) & 0x1ffu)};
    const uint32_t fine[2] = {fine0 | (down & 3u), fine0 | (up & 3u)};
    const uint32_t cyc = nco_chip_cycles;
    uint32_t late = 0, worst = 0;
    uint32_t t = esp_cpu_get_cycle_count() + 240u;
    while ((int32_t)(esp_cpu_get_cycle_count() - t) < 0) {
    }
    for (unsigned k = 0; k < nco_chips; k++) {
        const unsigned d = nco_dir[k];
        if (nco_order) {
            wr(NCO_TONE, tone[d]);
            wr(NCO_FINE, fine[d]);
        } else {
            wr(NCO_FINE, fine[d]);
            wr(NCO_TONE, tone[d]);
        }
        t += cyc;
        const uint32_t over = esp_cpu_get_cycle_count() - t;
        if ((int32_t)over > 0) {
            late++;
            if (over > worst)
                worst = over;
        }
        while ((int32_t)(esp_cpu_get_cycle_count() - t) < 0) {
        }
    }
    wr(NCO_TONE, base);
    wr(NCO_FINE, fine0);
    nco_late = late;
    nco_worst = worst;
}

/* Called from the receive loop with interrupts masked, once the block that held the frame end is done. */
static void ack_send(void)
{
    uint8_t psdu[5] = {0x02, 0x00, A.seq};
    const uint32_t c0 = esp_cpu_get_cycle_count();
    zb_psdu_set_fcs(psdu, sizeof psdu);
    nco_build(psdu, sizeof psdu);
    const uint32_t built = esp_cpu_get_cycle_count() - c0;
    if (built > A.build_max)
        A.build_max = built;
    wr(DUMP_CTRL, 0);
    const uint32_t start = A.due - 240u; /* nco_emit waits 240 cycles before the first chip */
    while ((int32_t)(esp_cpu_get_cycle_count() - (start - 50u * CYC_US)) < 0) {
    }
    tx_on(0, 0);
    if ((int32_t)(esp_cpu_get_cycle_count() - start) > 0)
        A.missed++;
    while ((int32_t)(esp_cpu_get_cycle_count() - start) < 0) {
    }
    const int32_t us = (int32_t)(esp_cpu_get_cycle_count() + 240u - (A.due - ZB_TURNAROUND_US * 16u * CYC_SAMPLE)) /
                       (int32_t)CYC_US;
    nco_emit();
    tx_off();
    tx_bursts++;
    A.sent++;
    A.start_sum += us;
    if (us < A.start_min)
        A.start_min = us;
    if (us > A.start_max)
        A.start_max = us;
    A.pending = false;
}

/* Our own frames through the loop on the chip: amplifier blocks off, transmit not forced, nothing radiated.
 * One snapshot of 1.02 ms holds a frame of up to 20 octets; the project's demodulator then decodes it. */
static void cmd_ncolb(unsigned n, unsigned len, unsigned gainv, unsigned show)
{
    if (len < 5 || len > 20)
        len = 5;
    unsigned good = 0, bad = 0, none = 0, wrong = 0, errsum = 0;
    uint32_t emit_us = 0;
    for (unsigned r = 0; r < n; r++) {
        uint8_t psdu[20] = {0x07, 0x00, (uint8_t)r};
        for (unsigned k = 3; k < len; k++)
            psdu[k] = (uint8_t)(r * 7u + k * 29u);
        zb_psdu_set_fcs(psdu, len);
        nco_build(psdu, len);
        uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
        engine_begin(3);
        const uint32_t fe_saved = rd(FE_CTRL);
        rom_stop_tx_tone(0);
        rom_pbus_debugmode();
        rom_pbus_force_test(4, 1, 0);
        rom_pbus_force_test(5, 1, 0);
        rom_pbus_force_test(0, 1, 0);
        rom_pbus_force_test(1, 1, 0x1f9);
        rom_pbus_force_test(1, 2, (uint16_t)(gainv & 0x1ffu));
        ram_set_txclk_en(1);
        rom_set_rxclk_en(1);
        esp_rom_delay_us(50);
        const uint32_t ctrl = 16380u | BIT(16);
        wr(DUMP_CTRL, ctrl | BIT(31));
        wr(DUMP_CTRL, ctrl | BIT(31) | BIT(19));
        wr(DUMP_CTRL, ctrl | BIT(31));
        const uint32_t c = esp_cpu_get_cycle_count();
        esp_rom_delay_us(30);
        const uint32_t c1 = esp_cpu_get_cycle_count();
        nco_emit();
        emit_us = (esp_cpu_get_cycle_count() - c1) / CYC_US;
        while (!(rd(DUMP_CTRL) & BIT(18)) && esp_cpu_get_cycle_count() - c < 3000u * CYC_US) {
        }
        rom_stop_tx_tone(0);
        wr(DUMP_CTRL, 0);
        rom_pbus_xpd_tx_off();
        ram_set_txclk_en(0);
        wr(FE_CTRL, (rd(FE_CTRL) & ~0x33f00u) | (fe_saved & 0x33f00u));
        rom_pbus_workmode();
        rom_pbus_xpd_tx_off();
        rom_pbus_xpd_rx_on(1);
        rom_set_rxclk_en(1);
        apply_gain();
        engine_end();
        XTOS_RESTORE_INTLEVEL(irq);
        last_n = 16380;
        const zb_demod_stats_t base = demod.stats;
        nframes = 0;
        zb_demod_reset(&demod);
        (void)zb_demod_feed(&demod, (const uint32_t *)(uintptr_t)mem, 16380, 0);
        if (demod.stats.good - base.good) {
            good++;
            errsum += frames[0].err;
            wrong += frames[0].len != len || memcmp(frames[0].psdu, psdu, len) != 0;
        } else if (demod.stats.bad_fcs - base.bad_fcs)
            bad++;
        else
            none++;
        if (show && r < show)
            flush_frames();
        nframes = 0;
        if ((r & 15u) == 15u)
            vTaskDelay(1);
    }
    printf("ncolb steps=%d att=%u chip=%u cycles invert=%d order=%u gain=0x%x: %u frames of %u octets (%u chips, %" PRIu32
           "us): valid FCS %u (other content %u), bad FCS %u, not found %u; mean chip errors x16 %u; late chips in the "
           "last frame %" PRIu32 ", worst by %" PRIu32 " cycles\n",
           nco_steps, nco_att, nco_chip_cycles, nco_invert, nco_order, gainv, n, len, nco_chips, emit_us, good, wrong, bad,
           none, good ? errsum / good : 0, nco_late, nco_worst);
    tune(channel); /* the receiver needs it after debug mode */
}

/* The same on air: n frames, gap_ms apart, frame type 7 (reserved, nobody answers) unless fcf is given. */
static void cmd_ncotx(unsigned n, unsigned len, unsigned gap_ms, unsigned pa, unsigned bb, unsigned fcf)
{
    if (n > 2000)
        n = 2000;
    if (len < 5 || len > ZB_PSDU_MAX)
        len = 5;
    if (!tx_allowed(n))
        return;
    uint32_t emit_us = 0, late = 0, worst = 0;
    for (unsigned r = 0; r < n; r++) {
        uint8_t psdu[ZB_PSDU_MAX] = {(uint8_t)(fcf ? fcf : 0x07u), (uint8_t)(fcf >> 8), (uint8_t)r};
        for (unsigned k = 3; k < len; k++)
            psdu[k] = (uint8_t)(r * 7u + k * 29u);
        zb_psdu_set_fcs(psdu, len);
        nco_build(psdu, len);
        uint32_t irq = XTOS_SET_INTLEVEL(XCHAL_EXCM_LEVEL);
        tx_on(pa, bb);
        const uint32_t c1 = esp_cpu_get_cycle_count();
        nco_emit();
        emit_us = (esp_cpu_get_cycle_count() - c1) / CYC_US;
        tx_off();
        XTOS_RESTORE_INTLEVEL(irq);
        tx_bursts++;
        late += nco_late;
        if (nco_worst > worst)
            worst = nco_worst;
        vTaskDelay(pdMS_TO_TICKS(gap_ms ? gap_ms : 1));
    }
    printf("ncotx ch=%d variant=%u pa=0x%x bb=0x%x steps=%d att=%u chip=%u cycles invert=%d: %u frames of %u octets, %" PRIu32
           "us each, tx_on=%" PRIu32 "us tx_off=%" PRIu32 "us, late chips %" PRIu32 " worst by %" PRIu32
           " cycles, bursts this boot=%u\n",
           channel, tx_variant, pa, bb, nco_steps, nco_att, nco_chip_cycles, nco_invert, n, len, emit_us,
           tx_on_cycles / CYC_US, tx_off_cycles / CYC_US, late, worst, tx_bursts);
    if (nco_retune) {
        const int64_t t0 = esp_timer_get_time();
        tune(channel);
        printf("retune %lldus\n", (long long)(esp_timer_get_time() - t0));
    }
}

/* ---- serial link test: host-to-board bytes at another baud rate (scripts/uart_rxtest.py) ----------- */

static uint8_t pattern(int k) { return (uint8_t)(k * 7 + (k >> 8) * 13 + 5); }

static void cmd_rxtest(int bytes, int baud)
{
    static uint8_t buf[256];
    printf("rxtest go %d %d\n", bytes, baud);
    fflush(stdout);
    uart_wait_tx_done(UART_NUM_0, portMAX_DELAY);
    uart_set_baudrate(UART_NUM_0, (uint32_t)baud);
    vTaskDelay(pdMS_TO_TICKS(20));
    uart_flush_input(UART_NUM_0);
    int got = 0, bad = 0, first = -1;
    for (int n; (n = uart_read_bytes(UART_NUM_0, buf, sizeof buf, pdMS_TO_TICKS(got ? 200 : 2000))) > 0;)
        for (int k = 0; k < n; k++, got++)
            if (buf[k] != pattern(got) && bad++ == 0)
                first = got;
    uart_set_baudrate(UART_NUM_0, 115200);
    vTaskDelay(pdMS_TO_TICKS(200));
    printf("rxtest baud=%d sent=%d got=%d bad=%d first_bad=%d\n", baud, bytes, got, bad, first);
}

/* ---- commands --------------------------------------------------------------------------------- */

static void info(void)
{
    esp_chip_info_t c;
    esp_chip_info(&c);
    uint32_t size = 0;
    esp_flash_get_physical_size(NULL, &size);
    const char *const idf = esp_get_idf_version();
    const soc_xtal_freq_t xtal = rtc_clk_xtal_freq_get();
    printf("hello: ESP32 rev v%d.%d, %d cores, flash %" PRIu32 " MB, idf %s, xtal %d MHz\n", c.revision / 100,
           c.revision % 100, c.cores, size >> 20, idf, (int)xtal);
    printf("ch=%d gain=%d (max %u) rate=%u heap free=%u largest=%u\n", channel, gain, gain_max, rate_hz,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    printf("regs: ctrl=%08" PRIx32 " index=%08" PRIx32 " lanes=%08" PRIx32 " rxgain=%08" PRIx32 " adc=%08" PRIx32
           " ahbsel=%08" PRIx32 "\n",
           rd(DUMP_CTRL), rd(DUMP_INDEX), rd(DUMP_LANES), rd(RX_GAIN), rd(ADC_CTRL),
           DPORT_REG_READ(DPORT_IRAM_DRAM_AHB_SEL_REG));
}

static void execute(char *line)
{
    char cmd[12] = "";
    unsigned long a[6] = {0};
    int n = sscanf(line, "%11s %li %li %li %li %li %li", cmd, (long *)&a[0], (long *)&a[1], (long *)&a[2],
                   (long *)&a[3], (long *)&a[4], (long *)&a[5]) - 1;
#define IS(s) (!strcmp(cmd, s))
    if (IS("info"))
        info();
    else if (IS("ch") && n >= 1 && a[0] >= 11 && a[0] <= 26) {
        tune((int)a[0]);
        printf("ch=%d %d MHz\n", channel, mhz_of(channel));
    } else if (IS("gain") && n >= 1) {
        gain = (long)a[0] < 0 ? -1 : (int)(a[0] > gain_max ? gain_max : a[0]);
        apply_gain();
        printf("gain=%d rxgain=%08" PRIx32 "\n", gain, rd(RX_GAIN));
    } else if (IS("lpf") && n >= 1) {
        lpf = (long)a[0] < 0 ? -1 : (int)(a[0] & 127u);
        lpf_known = false;
        tune(channel);
        printf("lpf=%d regs %u %u (calibrated %u %u)\n", lpf, rom_chip_i2c_readReg(0x67, 1, 1),
               rom_chip_i2c_readReg(0x67, 1, 2), lpf_cal[0], lpf_cal[1]);
    } else if (IS("listen"))
        cmd_listen(n >= 1 ? a[0] : 1000, n >= 2 ? a[1] : 1, n >= 3 && a[2], n >= 4 && a[3]);
    else if (IS("txallow") && n >= 1) {
        tx_channel = (int)a[0];
        printf("transmit probes allowed on channel %d only\n", tx_channel);
    } else if (IS("txcfg") && n >= 1) {
        tx_variant = a[0] & 7u;
        if (n >= 2)
            tx_settle_us = a[1];
        if (n >= 3)
            tx_dac_mode = a[2] & 7u;
        if (n >= 4)
            tx_dac_extra = (uint32_t)a[3] & 0x0ff00000u;
        if (n >= 5) {
            tx_mem_mode = a[4] & 3u;
            tx_prep = (unsigned)(a[4] >> 4) & 15u;
        }
        printf("tx variant=%u settle=%uus dac_mode=%u extra=%08" PRIx32 " mem_mode=%u prep=%u\n", tx_variant, tx_settle_us,
               tx_dac_mode, tx_dac_extra, tx_mem_mode, tx_prep);
    } else if (IS("txframe") && n >= 3)
        cmd_txframe(a[0], a[1], a[2], n >= 4 ? a[3] : 230, n >= 5 ? a[4] : 0x5a, 20, 3);
    else if (IS("txtone") && n >= 3)
        cmd_txtone(a[0], a[1], a[2], n >= 4 ? a[3] : 230, n >= 5 ? (long)a[4] : 1000, 0, 3, 10);
    else if (IS("txtrain") && n >= 3) /* the same, 1 ms apart, for a receiver that takes single snapshots */
        cmd_txtone(a[0], a[1], a[2], n >= 4 ? a[3] : 230, n >= 5 ? (long)a[4] : 1000, 0, 3, 1);
    else if (IS("txword") && n >= 4) { /* n bursts of one constant word, 1 ms apart */
        unsigned cnt = a[0] > 2000 ? 2000 : (unsigned)a[0];
        if (tx_allowed(cnt)) {
            fill((uint32_t)a[3]);
            tx_play(cnt, 16380, (unsigned)a[1], (unsigned)a[2], 1, 3, 0);
        }
    } else if (IS("txvt") && n >= 3)
        cmd_txvt((unsigned)a[0], (unsigned)a[1], (unsigned)a[2], n >= 4 ? (unsigned)a[3] : 28, n >= 5 ? (unsigned)a[4] : 0);
    else if (IS("txloop") && n >= 1)
        cmd_txloop((unsigned)a[0], n >= 2 ? (unsigned)a[1] : 0, n >= 3 ? (unsigned)a[2] : 0,
                   n >= 4 ? (unsigned)a[3] : 0, n >= 5 ? (unsigned)a[4] : 1, 0);
    else if (IS("lanes") && n >= 1) { /* capture with another lane selection, engine idle and playing */
        cmd_txloop(0, 0, 0, 0, 0, (uint32_t)a[0]);
        cmd_txloop(0, 0, 0, 0, 1, (uint32_t)a[0]);
    }
    else if (IS("fetch"))
        cmd_fetch(n >= 1 ? (unsigned)a[0] : 0, n >= 2 ? (unsigned)a[1] : 0, n >= 3 ? (unsigned)a[2] : 8);
    else if (IS("lb") && n >= 4)
        cmd_lb((unsigned)a[0], (unsigned)a[1], (unsigned)a[2], (unsigned)a[3], n >= 5 ? (unsigned)a[4] : 0,
               n >= 6 ? (unsigned)a[5] : 0);
    else if (IS("share") && n >= 3)
        cmd_share((unsigned)a[0], (unsigned)a[1], (unsigned)a[2], n >= 4 ? (unsigned)a[3] : 0);
    else if (IS("ncocfg")) { /* steps, attenuation in quarter dB, cycles per chip, invert, order of the two writes */
        if (n >= 1)
            nco_steps = (int)(long)a[0];
        if (n >= 2)
            nco_att = (unsigned)a[1] & 0xffu;
        if (n >= 3 && a[2] >= 60)
            nco_chip_cycles = (unsigned)a[2];
        if (n >= 4)
            nco_invert = a[3] != 0;
        if (n >= 5)
            nco_order = (unsigned)a[4] & 1u;
        if (n >= 6)
            nco_retune = a[5] != 0;
        printf("nco steps=%d att=%u chip=%u cycles invert=%d order=%u\n", nco_steps, nco_att, nco_chip_cycles, nco_invert,
               nco_order);
    } else if (IS("ncolb") && n >= 1)
        cmd_ncolb((unsigned)a[0], n >= 2 ? (unsigned)a[1] : 5, n >= 3 ? (unsigned)a[2] : 0x20, n >= 4 ? (unsigned)a[3] : 0);
    else if (IS("ncotx") && n >= 1)
        cmd_ncotx((unsigned)a[0], n >= 2 ? (unsigned)a[1] : 5, n >= 3 ? (unsigned)a[2] : 20, n >= 4 ? (unsigned)a[3] : 0,
                  n >= 5 ? (unsigned)a[4] : 0, n >= 6 ? (unsigned)a[5] : 0);
    else if (IS("spec") && last_n >= 4096)
        spectrum("spec");
    else if (IS("regs")) {
        state_read();
        state_print("rx state");
    } else if (IS("loopmarks") && n >= 1) {
        loop_marks = a[0] != 0;
        printf("loopmarks=%d\n", loop_marks);
    } else if (IS("tweak")) { /* tweak: forget all. tweak when addr mask value: add one */
        if (n < 4)
            ntweaks = 0;
        else if (ntweaks < 4 && (a[1] >> 12) >= 0x3ff44u && (a[1] >> 12) <= 0x3ff46u) {
            tweaks[ntweaks].when = a[0] ? 1 : 0;
            tweaks[ntweaks].addr = (uint32_t)a[1];
            tweaks[ntweaks].mask = (uint32_t)a[2];
            tweaks[ntweaks].value = (uint32_t)a[3];
            ntweaks++;
        }
        printf("tweaks=%u\n", ntweaks);
    } else if (IS("rxtest") && n >= 2)
        cmd_rxtest((int)a[0], (int)a[1]);
    else if (IS("gains"))
        cmd_gains(n >= 1 ? a[0] : 8, n >= 2 ? a[1] : 4);
    else if (IS("rate") && n >= 1) {
        rate_hz = a[0] == 80 ? 80000000 : a[0] == 40 ? 40000000 : 16000000;
        rate_bits = a[0] == 80 ? 0 : a[0] == 40 ? BIT(15) : BIT(16);
        printf("rate=%u\n", rate_hz);
    } else if (IS("cap"))
        cmd_cap(n >= 1 ? a[0] : 16380, n >= 2 ? a[1] : 3);
    else if (IS("scan"))
        cmd_scan(n >= 1 ? a[0] : 16);
    else if (IS("ring"))
        cmd_ring(n >= 1 ? a[0] : 5000, n >= 2 ? a[1] : 3, n >= 3 ? a[2] : 16383, n >= 4 && a[3]);
    else if (IS("rot") && n >= 2)
        cmd_rot(a[0], a[1], n >= 3 ? a[2] : 300, n >= 4 ? a[3] : 300, n >= 5 ? a[4] : 16383);
    else if (IS("modes"))
        cmd_modes();
    else if (IS("dacrb"))
        cmd_dacrb();
    else if (IS("dacrun") && n >= 2)
        cmd_dacrun(a[0], a[1], n >= 3 ? (uint32_t)a[2] : 0);
    else if (IS("cost"))
        cmd_cost(n >= 1 ? a[0] : 64, n >= 2 ? a[1] : 1024);
    else if (IS("rx"))
        cmd_rx(n >= 1 ? a[0] : 5000);
    else if (IS("frames")) {
        print_frames = n >= 1 && a[0];
        printf("frames=%d\n", print_frames);
    } else if (IS("peek") && n >= 1) {
        for (unsigned k = 0; k < (n >= 2 ? a[1] : 1); k++)
            printf("peek %08lx = %08" PRIx32 "\n", a[0] + 4 * k, rd(a[0] + 4 * k));
    } else if (IS("poke") && n >= 2) {
        wr(a[0], a[1]);
        printf("poke %08lx <- %08lx, reads %08" PRIx32 "\n", a[0], a[1], rd(a[0]));
    } else if (IS("dump") && last_n) {
        unsigned k = n >= 1 && a[0] < last_n ? a[0] : last_n;
        printf("dump %u ch=%d gain=%d rate=%u\n", k, channel, gain, rate_hz);
        for (unsigned j = 0; j < k; j++)
            printf("%05" PRIx32 "%c", mem[j] & 0xfffffu, (j & 15u) == 15u ? '\n' : ' ');
        printf("\nend\n");
    } else
        printf("? info | ch N | gain N | rate 16|40|80 | cap [n] [mode] | scan [bursts] | ring [us] [mode] [count] "
               "[pulse] | rot a b [us1] [us2] [count] | modes | dacrb | dacrun mode value | cost [reps] [block] | "
               "txallow ch | txcfg variant [settle] | txframe n pa bb [amp] [seq] | txtone n pa bb [amp] [khz] | "
               "txloop source [txon] [pa] [bb] [play] | loopmarks 0|1 | fetch [txon] [rate80] [reps] | "
               "ncocfg [steps] [att] [cycles] [invert] [order] | ncolb n [len] [gain] [show] | ncotx n [len] [gap] [pa] [bb] [fcf] | "
               "share owner play cap [how] | lb rfrx bb gain src [arg] [fe] | spec | regs | tweak [when addr mask value] | rxtest bytes baud | rx [ms] | listen [ms] [short] [quiet] | gains [bursts] | lpf N | frames 0|1 | peek a [n] | poke a v | dump [n]\n");
    printf("done\n");
}

void app_main(void); /* called by ESP-IDF; no header declares it */

void app_main(void)
{
    esp_log_level_set("*", ESP_LOG_WARN);
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        e = nvs_flash_init();
    }
    ESP_ERROR_CHECK(e);
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    /* As upstream: the Wi-Fi driver is started without a mode, so it brings the PHY up and sends nothing. */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_NULL));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));
    ESP_ERROR_CHECK(esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE));
    tune(channel);
    gain_max = (rd(RX_GAIN) >> 8) & 127u;
    zb_demod_init(&demod, on_event, NULL);

    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 4096, 0, 0, NULL, 0));
    uart_vfs_dev_use_driver(UART_NUM_0);
    setvbuf(stdin, NULL, _IONBF, 0);
    info();
    printf("ready\n");
    char line[96];
    for (;;) {
        if (!fgets(line, sizeof line, stdin)) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        line[strcspn(line, "\r\n")] = 0;
        if (line[0])
            execute(line);
    }
}
