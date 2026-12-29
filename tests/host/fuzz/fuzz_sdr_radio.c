// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The real-time radio layer: sdr_rt.c, sdr_render.c and sdr_ops.c as the firmware has them, with receive samples,
 * the orders of the host task and mishaps of the hardware, on a simulated dump engine, DAC and scheduler.
 * The simulation does what the hardware is believed to do, like the host test of sdr_radio (host_test/sdr_test.c),
 * which this one follows. Here it can also fail, starts anew for every input, and may start anywhere near the points
 * where the 32-bit clocks wrap. The three tasks are threads of which exactly one runs, the one whose clock is behind.
 *
 * Input: six octets of start options (see LLVMFuzzerTestOneInput), then operations, see operation().
 *
 * Checks: the sanitizers; the order of the register accesses; every sample reaches the demodulator from where the
 * engine wrote it; an ACK is sent only for a received frame with a good FCS that the model of the unit tests says
 * must have one, with its sequence number and frame-pending bit, 192 us after its end; a frame of the host goes on
 * air as it was given, and each accepted one is reported once, in order; a received frame reaches the host if and only
 * if its FCS is good, that model accepts it and the queue has room, once, in order, with the octets, channel and time
 * of its reception, and it is marked as acknowledged with frame pending if that ACK was sent; core 1 answers every
 * order. At the end, with the mishaps over and WITHOUT a reset, the radio must receive, acknowledge and send again.
 * Not shown: anything about time on the chip. The costs are constants. Received octets are compared with what the
 * demodulator found, and with what was on air only for the frame at the end; the demod target looks after the rest.
 * RSSI and LQI of a received frame are not checked.
 */
#include <pthread.h>

#include "fuzz.h"
#include "mac_model.h"
#include "sdr_rt_open.h"
#include "zb_demod.h"

#define US 240u /* cycles */
#define CTRL 0x60033d5cu
#define DACR 0x60033d64u
#define USAGE SENSITIVE_INTERNAL_SRAM_USAGE_3_REG
#define RING 16384u
#define GAIN 64u
#define RX_TIME_US 2 /* between two ways to reckon when a frame arrived */
#define TIME_MAX_US 40000u /* simulated, per input; an order that waits for a transmission may pass it */
#define PAN 0x1062u
#define SHORT 0x0000u
#define EXT UINT64_C(0x00124B0001020304)

/* Stand-ins for esp_sdr. sdr_rt.c declares them itself, so mock.h, which it includes, does not. */
extern bool esp_sdr_turn_retune;
extern uint32_t esp_sdr_turn_settle_us;
extern sdr_mutex_t esp_sdr_lock;
int esp_sdr_dac_begin(enum esp_sdr_rate r);
void esp_sdr_dac_end(void);
bool esp_sdr_rx_gain_refresh_after(uint32_t ms);
/* The computations with their cost: the build renames the calls in the firmware's sources to these. */
uint32_t cost_demod_feed(zb_demod_t *d, const uint32_t *w, uint32_t n, uint32_t first);
void cost_mod_patch(const zb_mod_t *m, uint32_t s, uint32_t n, uint32_t *b);
void cost_mod_render(const zb_mod_t *m, uint32_t pos, uint32_t *b, uint32_t n);

typedef struct {
    uint64_t start; /* cycle of chip 0 */
    uint8_t channel;
    int amplitude;
    zb_mod_t mod;
} air_t;

/* Everything that must be gone for the next input. */
static struct {
    /* mishaps and load */
    uint32_t demod_cost, wake_us, front_end_us;
    bool normal;          /* the load was never raised */
    uint8_t init_fails, tunes_fail, tunes_slow, front_end_fails, dac_dies;
    uint64_t stalled_until;
    uint32_t gain;
    uint32_t random;

    /* air */
    air_t air[8];
    unsigned air_n;
    uint32_t noise_state;
    int noise, carrier;
    uint64_t garbage_until;
    uint32_t garbage[16];
    uint8_t answer; /* how the other side acknowledges: 0 not */

    /* dump engine and DAC */
    uint32_t level, usage, usage_eff, cap_pos;
    uint64_t usage_at, cap_next;
    bool capturing, session, dac_on, dac_done, data, spoiled; /* spoiled: the DAC died during this transmission */
    uint64_t dac_start, dac_triggered, first_start;
    uint32_t dac_count, dac_mode, dac_read, dac_bank;
    uint32_t out_n; /* words of this transmission, holes included */
    uint8_t channel;

    /* host */
    bool enabled, scanning, promisc, paused;
    zb_mac_rx_cfg_t cfg;
    uint64_t match_changed;
    struct {
        uint8_t tid, seq, attempts;
        bool ack_request;
    } sent[RCP_TX_QUEUE_LEN];
    unsigned under_way;
    unsigned received, acks, done_ok;
    rcp_rx_frame_t due[RCP_RX_QUEUE_LEN]; /* received and not handed to the host yet, oldest first */
    unsigned due_n;
    bool room; /* the frame that ended last is one of them */
    rcp_rx_frame_t newest;
    uint32_t heartbeat;
} s;

uint32_t mock_banks[3u * RING];
static uint32_t truth[RING]; /* what the engine wrote at each position last */
static uint32_t out[12u * RING];
static zb_mod_wave_t air_wave;
static zb_mod_lut_t air_lut;
static rcp_radio_t radio;
#define R radio.ops

/* ---- scheduler ------------------------------------------------------------------------------- */

struct mock_task {
    void (*fn)(void *);
    void *arg;
    uint64_t clock, wake, last_yield;
    bool waiting, dead;
    uint32_t notified, value;
    pthread_cond_t cond;
    pthread_t id;
};
enum { HOST, RENDER, RADIO, TASKS };
static struct mock_task tasks[TASKS];
static unsigned ntasks;
static struct mock_task *running;
static bool stopping;
static __thread struct mock_task *self;
static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;

static uint64_t ready_at(const struct mock_task *t)
{
    if (t->dead)
        return UINT64_MAX;
    return t->waiting && !t->notified ? t->wake : t->clock;
}
static void await_turn(void)
{
    while (running != self)
        pthread_cond_wait(&self->cond, &big);
    if (stopping && self != &tasks[HOST]) {
        pthread_mutex_unlock(&big);
        pthread_exit(NULL);
    }
}
static void yield(void)
{
    struct mock_task *next = self;
    for (unsigned k = 0; k < ntasks; k++)
        if (ready_at(&tasks[k]) < ready_at(next))
            next = &tasks[k];
    if (next == self)
        return;
    running = next;
    pthread_cond_signal(&next->cond);
    await_turn();
}
static void *thread(void *p)
{
    self = p;
    pthread_mutex_lock(&big);
    await_turn();
    self->fn(self->arg);
    abort(); /* a task does not return */
}
static void stop_tasks(void)
{
    stopping = true;
    for (unsigned k = HOST + 1u; k < ntasks; k++) {
        running = &tasks[k];
        pthread_cond_signal(&tasks[k].cond);
        pthread_mutex_unlock(&big);
        FUZZ_CHECK(pthread_join(tasks[k].id, NULL) == 0);
        pthread_mutex_lock(&big);
        pthread_cond_destroy(&tasks[k].cond);
    }
    running = &tasks[HOST];
    stopping = false;
}
static void engine_run(void);
void mock_spend(uint32_t cycles)
{
    self->clock += cycles;
    if (self == &tasks[RADIO])
        engine_run();
    if (self->clock - self->last_yield > 720) {
        yield();
        self->last_yield = self->clock;
    }
}
int xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, uint32_t stack, void *arg, int prio,
                            TaskHandle_t *task, int core)
{
    (void)name, (void)stack, (void)prio;
    FUZZ_CHECK(ntasks < TASKS && core == (ntasks == RADIO)); /* the radio alone on core 1 */
    struct mock_task *t = &tasks[ntasks++];
    *t = (struct mock_task){.fn = fn, .arg = arg, .clock = self->clock, .last_yield = self->clock};
    pthread_cond_init(&t->cond, NULL);
    *task = t;
    FUZZ_CHECK(pthread_create(&t->id, NULL, thread, t) == 0);
    return pdPASS;
}
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return self; }
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks)
{
    (void)clear;
    FUZZ_CHECK(self != &tasks[RADIO] || s.level == 0); /* core 1 never sleeps with its interrupts masked */
    self->wake = ticks == portMAX_DELAY ? UINT64_MAX : self->clock + (uint64_t)ticks * 1000u * US;
    self->waiting = true;
    yield();
    self->waiting = false;
    if (!self->notified && self->clock < self->wake)
        self->clock = self->wake;
    const uint32_t n = self->notified;
    self->notified = 0;
    return n;
}
static void give(struct mock_task *t)
{
    const uint64_t then = self->clock + (uint64_t)s.wake_us * US;
    if (t->waiting && !t->notified && t->clock < then)
        t->clock = then;
    t->notified++;
}
void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *w) { (void)w; give(t); }
int xTaskNotifyGive(TaskHandle_t t) { give(t); return 1; }
int xTaskNotify(TaskHandle_t t, uint32_t v, int how) { (void)how; t->value = v; give(t); return 1; }
int xTaskNotifyWait(uint32_t a, uint32_t b, uint32_t *v, TickType_t ticks)
{
    (void)a, (void)b;
    const int r = ulTaskNotifyTake(1, ticks) != 0;
    *v = self->value;
    return r;
}
void vTaskDelay(TickType_t ticks) { mock_spend(ticks * 1000u * US); }
void vTaskDelete(TaskHandle_t t)
{
    FUZZ_CHECK(!t);
    self->dead = true;
    for (;;)
        yield();
}

/* ---- CPU --------------------------------------------------------------------------------------- */

uint32_t mock_intlevel(uint32_t l)
{
    const uint32_t old = s.level;
    s.level = l;
    return old;
}
uint32_t esp_cpu_get_cycle_count(void) { mock_spend(8); return (uint32_t)self->clock; }
void esp_rom_delay_us(uint32_t us) { mock_spend(us * US); }
int64_t esp_timer_get_time(void) { mock_spend(40); return (int64_t)(self->clock / US); }
uint32_t esp_random(void) { return s.random; }
int esp_efuse_mac_get_default(uint8_t *m)
{
    static const uint8_t mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    memcpy(m, mac, sizeof mac);
    return ESP_OK;
}
void esp_restart(void) { FUZZ_CHECK(!s.capturing && !s.session && s.level == 0); } /* core 1 is paused */

/* ---- air ----------------------------------------------------------------------------------------- */

static air_t *on_air(uint64_t start, const uint8_t *psdu, uint8_t len)
{
    air_t *a = &s.air[s.air_n++ % (sizeof s.air / sizeof s.air[0])];
    a->start = start;
    a->channel = s.channel;
    a->amplitude = 60;
    FUZZ_CHECK(zb_mod_init(&a->mod, &air_wave, psdu, len));
    return a;
}

static int noise(void)
{
    s.noise_state = s.noise_state * 1664525u + 1013904223u;
    return (int)((s.noise_state >> 24) * (2u * (uint32_t)s.noise + 1u) >> 8) - s.noise;
}
static int limited(int v) { return v > 511 ? 511 : v < -512 ? -512 : v; }

static uint32_t air_sample(uint64_t t)
{
    if (t < s.garbage_until)
        return s.garbage[t / 15u & 15u] | s.gain << 20;
    int i = noise() + s.carrier, q = noise(); /* a carrier in the middle of the channel */
    if (s.carrier && (t / 15u & 8u)) /* and one 1 MHz above it: the energy measurement removes DC */
        i -= 2 * s.carrier;
    for (unsigned k = 0; k < sizeof s.air / sizeof s.air[0]; k++) {
        const air_t *a = &s.air[k];
        if (!a->mod.symbols || a->channel != s.channel || t < a->start)
            continue;
        const uint64_t pos = (t - a->start) / 6u;
        if (pos >= zb_mod_samples(&a->mod))
            continue;
        uint32_t w;
        int32_t x, y;
        zb_mod_render(&a->mod, (uint32_t)pos, &w, 1);
        zb_port_tx_unpack(w, &x, &y);
        i += x * a->amplitude / ZB_MOD_AMPLITUDE_DEFAULT;
        q += y * a->amplitude / ZB_MOD_AMPLITUDE_DEFAULT;
    }
    return zb_port_rx_word(limited(i), limited(q), s.gain);
}

/* ---- dump engine and DAC --------------------------------------------------------------------------- */

static uint32_t bank_of(uint32_t usage)
{
    const uint32_t b = usage >> SENSITIVE_INTERNAL_SRAM_MAC_DUMP_USAGE_S & 15u;
    FUZZ_CHECK(b == 1 || b == 2 || b == 4);
    return b >> 1;
}

static void engine_run(void)
{
    const uint64_t now = self->clock;
    if (s.capturing && now < s.stalled_until && s.cap_next < now)
        s.cap_next = now; /* stands still, and goes on where it was */
    while (s.capturing && s.cap_next <= now) {
        if (s.usage_at && s.cap_next >= s.usage_at) {
            s.usage_eff = s.usage;
            s.usage_at = 0;
        }
        const uint32_t b = bank_of(s.usage_eff);
        FUZZ_CHECK(b != 0); /* that is the DAC's */
        mock_banks[b * RING + s.cap_pos] = truth[s.cap_pos] = air_sample(s.cap_next);
        s.cap_pos = (s.cap_pos + 1u) & (RING - 1u);
        s.cap_next += 15u;
    }
    while (s.dac_on && s.dac_read < s.dac_count && s.dac_start + s.dac_read * 6u <= now) {
        const uint64_t at = (s.dac_start - s.first_start) / 6u + s.dac_read;
        if (at < sizeof out / sizeof out[0]) {
            while (s.out_n < at)
                out[s.out_n++] = 0; /* the seam */
            out[at] = mock_banks[s.dac_bank * RING + s.dac_read];
            s.out_n = (uint32_t)at + 1u;
        }
        s.dac_read++;
    }
    /* Dead until the end of the transmission, unless it had finished before. */
    s.spoiled = s.spoiled || (s.dac_on && s.dac_dies && !s.dac_done);
    if (s.dac_on && s.dac_triggered && !s.spoiled && now >= s.dac_start + s.dac_count * 6u)
        s.dac_done = true;
}

uint32_t mock_reg_read(uint32_t reg)
{
    mock_spend(24);
    if (reg == CTRL + 4u)
        return s.cap_pos;
    if (reg == USAGE)
        return s.usage;
    FUZZ_CHECK(reg == DACR);
    return s.dac_mode | (s.dac_done ? BIT(18) : 0u);
}

static void check_ack_time(void);

void mock_reg_write(uint32_t reg, uint32_t v)
{
    mock_spend(12);
    const uint64_t now = self->clock;
    FUZZ_CHECK(!s.paused && self == &tasks[RADIO]);
    if (reg == USAGE) {
        s.usage = v;
        s.usage_at = now + 38u; /* the switch lands a few samples later */
        if (!s.capturing) {
            s.usage_eff = v;
            s.usage_at = 0;
        }
    } else if (reg == CTRL) {
        FUZZ_CHECK(!v || !s.session);
        if (v && !s.capturing) {
            s.cap_next = now + 30u;
            s.cap_pos = (s.cap_pos + 77u) & (RING - 1u);
        }
        s.capturing = v != 0;
    } else if (reg == DACR) {
        if (!v) {
            s.dac_on = s.dac_done = false;
            s.dac_triggered = 0;
        } else if (!s.dac_on) {
            FUZZ_CHECK(s.session && s.level == XCHAL_EXCM_LEVEL);
            s.dac_on = true;
            s.dac_start = now;
            s.dac_count = v & 16383u;
            s.dac_read = 0;
            s.dac_bank = bank_of(s.usage);
            if (!s.first_start) {
                s.first_start = now;
                s.data = sdr_rt_sends_data();
                if (!s.data)
                    check_ack_time();
            }
        } else if (v & BIT(19)) {
            FUZZ_CHECK(now - s.dac_start >= 20u * US);
            s.dac_triggered = now;
        }
        s.dac_mode = v & ~BIT(19);
    } else {
        FUZZ_CHECK(reg == 0x60033d90u && v == 0xc2040u);
    }
}

/* ---- what goes on air --------------------------------------------------------------------------------- */

static struct {
    uint8_t psdu[ZB_PSDU_MAX], len;
    bool ok;
} heard;

static bool heard_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    if (ev->kind == ZB_DEMOD_EV_END) {
        heard.len = ev->len;
        heard.ok = ev->fcs_ok;
        memcpy(heard.psdu, ev->psdu, ev->len);
    }
    return true;
}

/* A second receiver without noise listens to what the DAC played. */
static void listen_to_ourselves(void)
{
    static zb_demod_t d;
    uint32_t w[256];
    memset(&heard, 0, sizeof heard);
    zb_demod_init(&d, heard_event, NULL);
    const uint32_t lead = 512, samples = s.out_n / 5u * 2u + 2u * lead;
    for (uint32_t at = 0; at < samples; at += 256u) {
        for (uint32_t k = 0; k < 256u; k++) {
            const uint32_t from = (at + k - lead) * 5u / 2u;
            int32_t i = 0, q = 0;
            if (at + k >= lead && from < s.out_n)
                zb_port_tx_unpack(out[from], &i, &q);
            w[k] = zb_port_rx_word(i / 3, q / 3, GAIN);
        }
        FUZZ_CHECK(zb_demod_feed(&d, w, 256, at) == 256);
    }
}

static void check_ack_time(void)
{
    const int32_t late = (int32_t)((uint32_t)self->clock - sdr_rt_frame().end_cycle - ZB_TURNAROUND_US * US);
    FUZZ_CHECK(late >= 0 && late < 102 * (int32_t)US);
}

/* The rule that matters most: no ACK for a frame that has none coming (SECURITY.md). */
static void check_ack(void)
{
    const sdr_rt_frame_t f = sdr_rt_frame();
    const zb_mac_rx_cfg_t *cfg = sdr_rt_cfg();
    mac_model_t m;
    FUZZ_CHECK(f.len >= ZB_PSDU_MIN && f.len <= ZB_PSDU_MAX && zb_fcs16(f.psdu, f.len) == 0);
    mac_model(&m, cfg, f.psdu, f.len);
    FUZZ_CHECK(m.ack && s.room); /* a frame that the host will not get must be repeated */
    FUZZ_CHECK(heard.ok && heard.len == ZB_ACK_LEN && heard.psdu[2] == f.psdu[2]);
    /* The tables may have changed while the frame arrived, and the host's clock may be ahead: either answer is right. */
    if (s.first_start > s.match_changed + (uint64_t)(ZB_PPDU_US(ZB_PSDU_MAX) + 400u) * US)
        FUZZ_CHECK((heard.psdu[0] >> 4 & 1u) == m.fp);
    if (heard.psdu[0] >> 4 & 1u)
        s.due[s.due_n - 1u].flags = RCP_RX_FLAG_ACKED_FP;
    s.acks++;
}

/* A frame has ended, and the loop is about to decide what becomes of it. It must reach the host if the model says so. */
static void frame_ended(void)
{
    /* The host may empty the queue now, and then not before the loop has looked for room. */
    yield();
    self->last_yield = self->clock;
    const sdr_rt_frame_t f = sdr_rt_frame();
    mac_model_t m;
    mac_model(&m, sdr_rt_cfg(), f.psdu, f.len);
    s.room = zb_fcs16(f.psdu, f.len) == 0 && m.accept && s.due_n < RCP_RX_QUEUE_LEN;
    if (!s.room)
        return;
    const uint64_t end = self->clock - ((uint32_t)self->clock - f.end_cycle);
    rcp_rx_frame_t *d = &s.due[s.due_n++];
    *d = (rcp_rx_frame_t){.timestamp_us = end / US - (ZB_PPDU_US(f.len) - ZB_SHR_US), .channel = s.channel, .len = f.len};
    memcpy(d->psdu, f.psdu, f.len);
}

static void check_data(void)
{
    const rcp_tx_request_t *q = zb_txq_peek(&sdr.txq);
    FUZZ_CHECK(q && s.channel == q->channel);
    if (s.out_n < ZB_TX_SPS * ZB_PPDU_SYMBOLS(q->len))
        return; /* broken off, and to be reported so */
    FUZZ_CHECK(heard.ok && heard.len == q->len && memcmp(heard.psdu, q->psdu, q->len) == 0);
    if (!s.answer || !(q->psdu[0] & 0x20u))
        return;
    uint8_t ack[ZB_ACK_LEN];
    zb_mac_build_ack(ack, (uint8_t)(q->psdu[2] + (s.answer >> 1 & 1u)), s.answer & 4u);
    (void)on_air(s.first_start + (ZB_PPDU_US(q->len) + ZB_TURNAROUND_US + (s.answer >> 3) * 32u) * US, ack, ZB_ACK_LEN);
}

/* ---- driver ---------------------------------------------------------------------------------------------- */

bool esp_sdr_turn_retune;
uint32_t esp_sdr_turn_settle_us;
sdr_mutex_t esp_sdr_lock;

static bool mishap(uint8_t *left)
{
    if (!*left)
        return false;
    --*left;
    return true;
}
int esp_sdr_init(void) { mock_spend(1000); return s.init_fails ? -1 : 0; }
int esp_sdr_set_freq(uint32_t mhz)
{
    FUZZ_CHECK(!s.capturing && !s.level && !s.session);
    FUZZ_CHECK(mhz >= 2405 && mhz <= 2480 && mhz % 5u == 0);
    mock_spend((mishap(&s.tunes_slow) ? 6300u : 3900u) * US);
    if (mishap(&s.tunes_fail))
        return -ERANGE;
    s.channel = (uint8_t)((mhz - 2405u) / 5u + ZB_CHANNEL_MIN);
    return 0;
}
int esp_sdr_rx_set_gain(int v) { return v == (int)GAIN ? 0 : -1; }
int esp_sdr_tx_set_gain(int v)
{
    FUZZ_CHECK(v >= 0 && v <= CONFIG_SDR_RADIO_TX_STEP_MAX); /* never more power than allowed */
    return 0;
}
bool esp_sdr_rx_gain_refresh_after(uint32_t ms)
{
    mock_spend(2000);
    if (ms == 0)
        s.gain = GAIN;
    return false;
}
int esp_sdr_dac_begin(enum esp_sdr_rate r)
{
    (void)r;
    FUZZ_CHECK(!s.capturing && !s.session);
    mock_spend(s.front_end_us * US);
    if (mishap(&s.front_end_fails))
        return -EIO;
    s.session = true;
    s.spoiled = false;
    s.first_start = 0;
    s.out_n = 0;
    return 0;
}
void esp_sdr_dac_end(void)
{
    FUZZ_CHECK(s.session);
    if (s.first_start && !s.spoiled) {
        listen_to_ourselves();
        if (s.data)
            check_data();
        else
            check_ack();
    }
    (void)mishap(&s.dac_dies);
    s.session = s.dac_on = false;
    mock_spend(75u * US);
}

uint32_t cost_demod_feed(zb_demod_t *d, const uint32_t *w, uint32_t n, uint32_t first)
{
    if (s.normal) /* else the engine may have come round and written over it */
        for (uint32_t j = 0; j < n; j++)
            FUZZ_CHECK(w[j] == truth[(first + j) & (RING - 1u)]);
    for (uint32_t k = 0; k < n;) {
        const uint32_t m = n - k < 64u ? n - k : 64u;
        mock_spend(m * s.demod_cost);
        const uint32_t good = d->stats.good;
        const uint32_t used = zb_demod_feed(d, w + k, m, first + k);
        k += used;
        const bool ended = sdr_rt_frame_ended(); /* perhaps with the last sample of the piece */
        FUZZ_CHECK(ended || d->stats.good == good);
        if (ended)
            frame_ended();
        if (used < m || ended)
            return k;
    }
    return n;
}
void cost_mod_patch(const zb_mod_t *m, uint32_t symbol, uint32_t n, uint32_t *b)
{
    mock_spend(n * 2300u);
    zb_mod_patch(m, symbol, n, b);
}
void cost_mod_render(const zb_mod_t *m, uint32_t pos, uint32_t *b, uint32_t n)
{
    zb_mod_render(m, pos, b, n);
    mock_spend(n / 2u * 7u);
}

/* ---- host task ---------------------------------------------------------------------------------------------- */

static void on_rx(void *ctx, const rcp_rx_frame_t *f)
{
    (void)ctx;
    const rcp_rx_frame_t *d = &s.due[0];
    FUZZ_CHECK(s.due_n);
    FUZZ_CHECK(f->len == d->len && memcmp(f->psdu, d->psdu, d->len) == 0);
    FUZZ_CHECK(f->channel == d->channel && f->flags == d->flags);
    const int64_t off = (int64_t)(f->timestamp_us - d->timestamp_us);
    FUZZ_CHECK(off >= -RX_TIME_US && off <= RX_TIME_US);
    memmove(&s.due[0], &s.due[1], --s.due_n * sizeof s.due[0]);
    s.newest = *f;
    s.received++;
}
static void on_tx(void *ctx, const rcp_tx_result_t *r)
{
    (void)ctx;
    FUZZ_CHECK(s.under_way && r->tid == s.sent[0].tid);
    FUZZ_CHECK((unsigned)r->status <= RCP_TX_FAILED && r->attempts <= s.sent[0].attempts);
    if (r->acked)
        FUZZ_CHECK(r->status == RCP_TX_OK && s.sent[0].ack_request && r->ack_seq == s.sent[0].seq);
    if (r->status == RCP_TX_OK) {
        FUZZ_CHECK(r->attempts > 0 && r->acked == s.sent[0].ack_request);
        s.done_ok++;
    }
    memmove(&s.sent[0], &s.sent[1], --s.under_way * sizeof s.sent[0]);
}
static void on_scan(void *ctx, uint8_t channel, int8_t dbm)
{
    (void)ctx, (void)dbm;
    FUZZ_CHECK(s.scanning && channel >= ZB_CHANNEL_MIN && channel <= ZB_CHANNEL_MAX);
    s.scanning = false;
}
static void on_radio_reset(void *ctx, rcp_reset_reason_t r)
{
    (void)ctx, (void)r;
    FUZZ_CHECK(false); /* this radio never does */
}

static void run_us(uint32_t us)
{
    const uint64_t end = self->clock + (uint64_t)us * US;
    while (self->clock < end) {
        const uint64_t left = end - self->clock;
        mock_spend((uint32_t)(left < 200u * US ? left : 200u * US));
        R->process(radio.ctx);
    }
}

static void check_config(void)
{
    const zb_mac_rx_cfg_t *c = sdr_rt_cfg();
    FUZZ_CHECK(c->rx_on == s.cfg.rx_on && c->promisc == s.cfg.promisc && c->pan_id == s.cfg.pan_id);
    FUZZ_CHECK(c->short_addr == s.cfg.short_addr && c->ext_addr == s.cfg.ext_addr);
}

/* An order that changes one field and cannot fail. */
static void set(rcp_err_t e)
{
    FUZZ_CHECK(e == RCP_OK);
    check_config();
}

static void enable(bool on)
{
    const rcp_err_t e = R->set_enabled(radio.ctx, on);
    FUZZ_CHECK(e == RCP_OK || (on && e == RCP_ERR_FAILED));
    s.enabled = on && e == RCP_OK;
    if (!on)
        s.scanning = false;
}

static void reset(void)
{
    FUZZ_CHECK(R->reset(radio.ctx) == RCP_OK);
    s.enabled = s.scanning = false;
    s.under_way = s.due_n = 0;
    s.match_changed = self->clock;
    s.cfg = (zb_mac_rx_cfg_t){.pan_id = 0xFFFF, .short_addr = 0xFFFE, .ext_addr = UINT64_C(0x021122FFFE334455)};
    check_config();
}

static void submit(const rcp_tx_request_t *q)
{
    if (s.under_way == RCP_TX_QUEUE_LEN)
        return; /* the caller's limit */
    const bool good = q->len >= ZB_PSDU_MIN && q->len <= ZB_PSDU_MAX && q->channel >= ZB_CHANNEL_MIN &&
                      q->channel <= ZB_CHANNEL_MAX && q->rx_channel_after >= ZB_CHANNEL_MIN &&
                      q->rx_channel_after <= ZB_CHANNEL_MAX && q->max_backoffs <= RCP_TX_MAX_BACKOFFS &&
                      q->max_retries <= RCP_TX_MAX_RETRIES;
    const rcp_err_t e = R->submit_tx(radio.ctx, q);
    FUZZ_CHECK(e == (!s.enabled ? RCP_ERR_INVALID_STATE : good ? RCP_OK : RCP_ERR_INVALID_ARG));
    if (e != RCP_OK)
        return;
    s.sent[s.under_way].tid = q->tid;
    s.sent[s.under_way].seq = q->psdu[2];
    s.sent[s.under_way].attempts = (uint8_t)(q->max_retries + 1u);
    s.sent[s.under_way++].ack_request = q->psdu[0] & 0x20u;
}

/* A frame that somebody could have sent to us. what: bits 0-2 kind, 3 wrong PAN, 4 wrong address. */
static uint8_t plausible(uint8_t *psdu, uint8_t what, uint8_t seq, uint8_t more)
{
    static const uint16_t fcf[8] = {0x8861, 0x8863, 0xCC63, 0x8841, 0x8863, 0xC863, 0x0002, 0x8000};
    const mac_addrs_t a = {
        .dst_pan = (uint16_t)(s.cfg.pan_id ^ (what & 8u ? 1u : 0u)),
        .src_pan = s.cfg.pan_id,
        .dst_short = (what & 7u) == 3u ? 0xFFFFu : (uint16_t)(s.cfg.short_addr ^ (what & 16u ? 0x100u : 0u)),
        .src_short = 0x1234,
        .dst_ext = s.cfg.ext_addr ^ (what & 16u ? 1u : 0u),
        .src_ext = EXT + 1u,
    };
    unsigned n = mac_build(psdu, fcf[what & 7u], seq, &a);
    if ((psdu[0] & 7u) == ZB_MAC_TYPE_COMMAND)
        psdu[n++] = 4; /* Data Request */
    if ((psdu[0] & 7u) != ZB_MAC_TYPE_ACK)
        for (; more && n < ZB_PSDU_MAX - ZB_FCS_LEN; more--)
            psdu[n++] = more;
    n += ZB_FCS_LEN;
    zb_psdu_set_fcs(psdu, n);
    return (uint8_t)n;
}

static void configure(fuzz_in_t *in, uint8_t which)
{
    void *const p = radio.ctx;
    int8_t actual;
    switch (which & 7u) {
    case 0: {
        const uint8_t c = fuzz_u8(in) & 31u;
        const bool good = c >= ZB_CHANNEL_MIN && c <= ZB_CHANNEL_MAX;
        const rcp_err_t e = R->set_channel(p, c);
        if (!good)
            FUZZ_CHECK(e == RCP_ERR_INVALID_ARG);
        else if (e == RCP_ERR_INVALID_STATE)
            FUZZ_CHECK(s.scanning);
        else
            FUZZ_CHECK(e == RCP_OK || e == RCP_ERR_FAILED);
        break;
    }
    case 1: s.cfg.rx_on = which & 8u; set(R->set_rx_on(p, s.cfg.rx_on)); break;
    case 2: s.cfg.pan_id = fuzz_u16(in); set(R->set_pan_id(p, s.cfg.pan_id)); break;
    case 3: s.cfg.short_addr = fuzz_u16(in); set(R->set_short_addr(p, s.cfg.short_addr)); break;
    case 4: s.cfg.ext_addr = fuzz_u64(in); set(R->set_ext_addr(p, s.cfg.ext_addr)); break;
    case 5: s.cfg.promisc = (rcp_promisc_t)(fuzz_u8(in) % 3u); set(R->set_promiscuous(p, s.cfg.promisc)); break;
    case 6: {
        const int8_t dbm = (int8_t)fuzz_u8(in);
        FUZZ_CHECK(R->set_tx_power(p, dbm, &actual) == RCP_OK);
        FUZZ_CHECK(actual <= dbm || actual == sdr_tx_step_dbm(0));
        break;
    }
    default: FUZZ_CHECK(R->set_cca_threshold(p, (int8_t)fuzz_u8(in)) == RCP_OK); break;
    }
}

static void change_tables(fuzz_in_t *in, uint8_t how)
{
    uint16_t shorts[RCP_SRC_MATCH_MAX + 2u];
    uint64_t exts[RCP_SRC_MATCH_MAX + 2u];
    const size_t n = fuzz_u8(in) % (RCP_SRC_MATCH_MAX + 3u);
    const uint8_t first = fuzz_u8(in);
    for (size_t i = 0; i < n; i++) {
        shorts[i] = (uint16_t)(0x1234u - first + i);
        exts[i] = EXT + 1u - first + i;
    }
    const rcp_src_match_op_t op = (rcp_src_match_op_t)(fuzz_u8(in) % 3u);
    FUZZ_CHECK(R->src_match_enable(radio.ctx, how & 1u) == RCP_OK);
    const rcp_err_t e = how & 2u ? R->src_match_ext(radio.ctx, op, exts, n) : R->src_match_short(radio.ctx, op, shorts, n);
    FUZZ_CHECK(e == RCP_OK || e == RCP_ERR_NO_MEM || (e == RCP_ERR_NOT_FOUND && op == RCP_SRC_MATCH_REMOVE));
    s.match_changed = self->clock;
}

static void go_wrong(fuzz_in_t *in, uint8_t what)
{
    const uint8_t arg = fuzz_u8(in);
    switch (what & 7u) {
    case 0: s.stalled_until = self->clock + arg * 16u * US; break;
    case 1: s.gain = arg; break;
    case 2: s.tunes_fail = arg & 7u; break;
    case 3: s.tunes_slow = arg & 7u; break;
    case 4: s.front_end_fails = arg & 3u; break;
    case 5: s.dac_dies = arg & 3u; break;
    case 6: /* too slow: 15 cycles per sample are all there is */
        s.demod_cost = 8u + (arg & 31u);
        s.normal = false;
        break;
    default:
        s.wake_us = arg;
        s.front_end_us = 40u + arg;
        break;
    }
}

static void operation(fuzz_in_t *in)
{
    const uint8_t op = fuzz_u8(in), more = op >> 4;
    uint8_t psdu[ZB_PSDU_MAX];
    switch (op & 15u) {
    case 0: run_us(8u * fuzz_u8(in)); break;
    case 1: run_us(64u * fuzz_u8(in)); break;
    case 2: { /* any octets: bit 0 good FCS, 1 another PHR, 2 weak, 3 at once, perhaps over another frame */
        const uint32_t wait = more & 8u ? 0 : 16u * fuzz_u8(in);
        const uint8_t phr = more & 2u ? fuzz_u8(in) : 0;
        const uint8_t len = (uint8_t)(ZB_PSDU_MIN + fuzz_u8(in) % (ZB_PSDU_MAX - ZB_PSDU_MIN + 1u));
        fuzz_bytes(in, psdu, len);
        if (more & 1u)
            zb_psdu_set_fcs(psdu, len);
        air_t *a = on_air(self->clock + wait * US, psdu, len);
        if (more & 2u)
            a->mod.ppdu[ZB_SHR_LEN] = phr;
        if (more & 4u)
            a->amplitude = fuzz_u8(in);
        break;
    }
    case 3: {
        const uint8_t what = fuzz_u8(in), seq = fuzz_u8(in), body = fuzz_u8(in) & 127u;
        const uint8_t len = plausible(psdu, what, seq, body);
        (void)on_air(self->clock + 100u * US, psdu, len);
        run_us((uint32_t)(300u + ZB_PPDU_US(len) + 128u * more));
        break;
    }
    case 4: { /* any request */
        rcp_tx_request_t q = {.tid = more, .csma = true, .tx_power_dbm = RCP_TX_POWER_DEFAULT};
        const uint8_t flags = fuzz_u8(in);
        q.len = fuzz_u8(in);
        q.channel = (uint8_t)(flags & 1u ? fuzz_u8(in) & 31u : s.channel);
        q.rx_channel_after = (uint8_t)(flags & 2u ? fuzz_u8(in) & 31u : s.channel);
        q.csma = !(flags & 4u);
        q.max_backoffs = flags & 8u ? fuzz_u8(in) & 7u : 1;
        q.max_retries = flags & 16u ? fuzz_u8(in) & 15u : 1;
        q.timed = flags & 32u;
        q.sfd_at_us = (uint32_t)(self->clock / US) + (uint32_t)(int32_t)(int16_t)(q.timed ? fuzz_u16(in) : 0);
        if (flags & 64u)
            q.tx_power_dbm = (int8_t)fuzz_u8(in);
        const uint8_t chosen = fuzz_u8(in) & 31u;
        memset(q.psdu, 0x55, sizeof q.psdu);
        fuzz_bytes(in, q.psdu, chosen);
        submit(&q);
        break;
    }
    case 5: { /* a usual one, and how it is answered */
        rcp_tx_request_t q = {.tid = more, .channel = s.channel, .rx_channel_after = s.channel, .csma = true,
                              .max_backoffs = 2, .max_retries = 1, .tx_power_dbm = RCP_TX_POWER_DEFAULT};
        s.answer = fuzz_u8(in);
        const uint8_t seq = fuzz_u8(in);
        q.len = plausible(q.psdu, 0, seq, fuzz_u8(in) & 127u);
        submit(&q);
        break;
    }
    case 6: configure(in, more); break;
    case 7: change_tables(in, more); break;
    case 8: {
        const uint8_t channel = fuzz_u8(in) & 31u, ms = more & 7u;
        const bool good = channel >= ZB_CHANNEL_MIN && channel <= ZB_CHANNEL_MAX && ms;
        const rcp_err_t e = R->energy_scan(radio.ctx, channel, ms);
        FUZZ_CHECK(e == (!s.enabled || s.scanning ? RCP_ERR_INVALID_STATE : good ? RCP_OK : RCP_ERR_INVALID_ARG));
        s.scanning = s.scanning || e == RCP_OK;
        break;
    }
    case 9: go_wrong(in, more); break;
    case 10: /* interference */
        if (more & 1u) {
            for (unsigned k = 0; k < 16u; k++) {
                const uint8_t i = fuzz_u8(in), q = fuzz_u8(in);
                s.garbage[k] = zb_port_rx_word((int32_t)(i << 2) - 512, (int32_t)(q << 2) - 512, 0);
            }
            s.garbage_until = self->clock + fuzz_u8(in) * 16u * US;
        }
        if (more & 2u)
            s.noise = fuzz_u8(in);
        if (more & 4u)
            s.carrier = fuzz_u8(in);
        break;
    case 11: enable(more & 1u); break;
    case 12: reset(); break;
    case 13:
        if (more & 1u) {
            R->platform_reset(radio.ctx); /* here esp_restart() comes back, and the radio is paused */
        } else {
            FUZZ_CHECK(sdr_radio_pause());
        }
        s.paused = true;
        FUZZ_CHECK(!s.capturing && !s.session && s.level == 0); /* flash may be written now */
        run_us(64u * fuzz_u8(in));
        s.paused = false;
        sdr_radio_resume();
        break;
    case 14: {
        int8_t dbm;
        rcp_radio_info_t info;
        rcp_radio_stats_t stats;
        sdr_radio_diag_t diag;
        const rcp_err_t e = R->get_rssi(radio.ctx, &dbm);
        FUZZ_CHECK((e == RCP_OK) == (dbm != ZB_DBM_INVALID));
        R->get_info(radio.ctx, &info);
        R->get_stats(radio.ctx, &stats);
        sdr_radio_get_diag(&diag);
        FUZZ_CHECK(diag.result_overflow == 0 && diag.cmd_timeouts == 0);
        break;
    }
    default:
        if (more) {
            vTaskDelay(more); /* the host is busy elsewhere, and received frames pile up */
        } else {
            ulTaskNotifyTake(1, 1);
            R->process(radio.ctx);
        }
        break;
    }
}

/* Whatever came before: now a normal day, without a reset. */
static void still_works(void)
{
    uint8_t psdu[ZB_PSDU_MAX];
    void *const p = radio.ctx;
    s.stalled_until = s.garbage_until = 0;
    s.tunes_fail = s.tunes_slow = s.front_end_fails = s.dac_dies = 0;
    s.demod_cost = 11;
    s.wake_us = 10;
    s.front_end_us = 80;
    s.gain = GAIN;
    s.noise = 4;
    s.carrier = 0;
    s.answer = 0;
    enable(false);
    memset(s.air, 0, sizeof s.air); /* afterwards: the frame that was on its way may have been answered */
    run_us(200);
    FUZZ_CHECK(s.under_way == 0 && s.due_n == 0); /* all reported */
    s.cfg.rx_on = true;
    s.cfg.promisc = RCP_PROMISC_OFF;
    s.cfg.pan_id = PAN;
    s.cfg.short_addr = SHORT;
    FUZZ_CHECK(R->set_channel(p, 15) == RCP_OK && R->set_rx_on(p, true) == RCP_OK);
    FUZZ_CHECK(R->set_promiscuous(p, RCP_PROMISC_OFF) == RCP_OK && R->set_pan_id(p, PAN) == RCP_OK);
    set(R->set_short_addr(p, SHORT));
    enable(true);
    FUZZ_CHECK(s.enabled && s.channel == 15);
    const uint32_t beats = sdr_radio_heartbeat();
    run_us(500);
    FUZZ_CHECK(sdr_radio_heartbeat() != beats);

    const unsigned received = s.received, acks = s.acks, done = s.done_ok;
    uint8_t len = plausible(psdu, 1, 0x5A, 0);
    (void)on_air(self->clock + 100u * US, psdu, len);
    run_us(ZB_PPDU_US(len) + 1000u);
    FUZZ_CHECK(s.received == received + 1u && s.acks == acks + 1u);
    FUZZ_CHECK(s.newest.len == len && memcmp(s.newest.psdu, psdu, len) == 0);

    rcp_tx_request_t q = {.tid = 1, .channel = 15, .rx_channel_after = 15, .tx_power_dbm = RCP_TX_POWER_DEFAULT};
    q.len = plausible(q.psdu, 0, 0x5B, 3);
    s.answer = 1;
    submit(&q);
    run_us(3500);
    FUZZ_CHECK(s.under_way == 0 && s.done_ok == done + 1u);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const rcp_radio_callbacks_t callbacks = {on_rx, on_tx, on_scan, on_radio_reset};
    fuzz_in_t in = {data, size};
    if (!air_wave.lut)
        zb_mod_wave_init(&air_wave, ZB_MOD_AMPLITUDE_DEFAULT, false, &air_lut);
    memset(&s, 0, sizeof s);
    memset(&sdr, 0, sizeof sdr);
    memset(mock_banks, 0, sizeof mock_banks);
    memset(truth, 0, sizeof truth);
    sdr_rt_forget();
    esp_sdr_turn_retune = true;
    esp_sdr_lock = 0;
    s.demod_cost = 11;
    s.normal = true;
    s.wake_us = 10;
    s.front_end_us = 80;
    s.gain = GAIN;
    s.noise = 4;
    s.channel = ZB_CHANNEL_MIN;

    /* Options: bits 0-1 which clock wraps, 2 configured and enabled as usual, 3 the driver does not start;
     * how long before the wrap (two octets); random numbers of CSMA and of the noise; ring position. */
    const uint8_t options = fuzz_u8(&in);
    const uint64_t before = (uint64_t)fuzz_u16(&in) * US;
    s.random = fuzz_u8(&in);
    s.noise_state = fuzz_u8(&in);
    s.cap_pos = fuzz_u8(&in) * 64u;
    s.init_fails = options >> 3 & 1u;
    static const uint64_t wrap[4] = {0, UINT64_C(1) << 32, (UINT64_C(1) << 32) * US, UINT64_C(1) << 31};
    const uint64_t at = wrap[options & 3u];

    pthread_mutex_lock(&big);
    ntasks = 1;
    self = running = &tasks[HOST];
    tasks[HOST] = (struct mock_task){.clock = at > before ? at - before : 1000u * US};
    tasks[HOST].last_yield = tasks[HOST].clock;
    pthread_cond_init(&tasks[HOST].cond, NULL);

    const bool started = sdr_radio_start(&radio, self);
    FUZZ_CHECK(started != (s.init_fails != 0));
    if (started) {
        R->attach(radio.ctx, &callbacks, NULL);
        reset();
        if (options & 4u) {
            s.cfg.pan_id = PAN;
            s.cfg.short_addr = SHORT;
            s.cfg.rx_on = true;
            FUZZ_CHECK(R->set_pan_id(radio.ctx, PAN) == RCP_OK && R->set_short_addr(radio.ctx, SHORT) == RCP_OK);
            set(R->set_rx_on(radio.ctx, true));
            enable(true);
        }
        const uint64_t end = self->clock + (uint64_t)TIME_MAX_US * US;
        while (in.left && self->clock < end)
            operation(&in);
        still_works();
        FUZZ_CHECK(sdr.diag.result_overflow == 0 && sdr.diag.cmd_timeouts == 0);
    }
    stop_tasks();
    pthread_cond_destroy(&tasks[HOST].cond);
    pthread_mutex_unlock(&big);
    return 0;
}
